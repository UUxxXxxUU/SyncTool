// RrsMemAgent.exe — Unified pure-C++17 native Win32 memory leak monitoring agent.
// Zero Qt, zero .NET, zero WPR, zero PowerShell dependency; runs identically locally or remotely.
// Features:
//   1. --enum-processes [--highlight-dir <dir>] [--out <file>]
//   2. --run --workdir <dir>
//      - Layer 0: Private / WS / Handles / Threads / GDI / USER / CPU% / GPU VRAM (pdh.dll)
//      - Layer 1: VirtualQueryEx breakdown (Private Small/Large, Mapped, Image, Reserve) + Thread->Module attribution + PE RSDS modules
//      - Zero-intrusion Real-Time Dual-Source ETW (Kernel VirtualAlloc + StackWalk & NT Heap ETW) with live Alloc-Free diff
//      - Optional Dev Precision Hook controller (injects RrsMemHook64.dll, polls Named Pipe, pprof baseline diff, clean detach)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <evntcons.h>
#include <evntrace.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <winternl.h>

#include "../common/agent_utils.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "user32.lib")

namespace {

using namespace RrsAgent;

// ===== Known ETW GUIDs =====
// Kernel PageFault_V2 GUID (VirtualAlloc opcode 98, VirtualFree opcode 99): {3d6fa8d3-fe05-11d0-9dda-00c04fd7ba7c}
static const GUID kPageFaultGuid = {0x3d6fa8d3, 0xfe05, 0x11d0, {0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c}};
// Kernel StackWalk GUID (opcode 32): {def2fe46-7bd6-4b80-bd94-f57fe20d0ce3}
static const GUID kStackWalkGuid = {0xdef2fe46, 0x7bd6, 0x4b80, {0xbd, 0x94, 0xf5, 0x7f, 0xe2, 0x0d, 0x0c, 0xe3}};
// Windows NT Heap Trace Provider: {222962ab-6180-4b88-a825-346b75f2a24a}
static const GUID kHeapTraceGuid = {0x222962ab, 0x6180, 0x4b88, {0xa8, 0x25, 0x34, 0x6b, 0x75, 0xf2, 0xa2, 0x4a}};

constexpr uint8_t kOpVirtualAlloc = 98;
constexpr uint8_t kOpVirtualFree = 99;
constexpr uint8_t kOpStackWalk = 32;

// ===== Process Enumeration & Layer 0 Helpers =====
struct EnumWinCtx
{
    std::unordered_map<DWORD, std::string> titles;
};

BOOL CALLBACK enumWindowsProc(HWND hwnd, LPARAM lParam)
{
    if (!IsWindowVisible(hwnd)) return TRUE;
    int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return TRUE;
    auto *ctx = reinterpret_cast<EnumWinCtx *>(lParam);
    if (ctx->titles.find(pid) != ctx->titles.end()) return TRUE;
    std::wstring buf(static_cast<size_t>(len) + 1, L'\0');
    int copied = GetWindowTextW(hwnd, buf.data(), len + 1);
    if (copied > 0) {
        buf.resize(static_cast<size_t>(copied));
        ctx->titles.emplace(pid, wideToUtf8(buf));
    }
    return TRUE;
}

std::string queryProcessArch(HANDLE hProc)
{
    using FnIsWow64Process2 = BOOL (WINAPI *)(HANDLE, USHORT *, USHORT *);
    static auto fn2 = reinterpret_cast<FnIsWow64Process2>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2"));
    if (fn2) {
        USHORT procMach = 0, nativeMach = 0;
        if (fn2(hProc, &procMach, &nativeMach)) {
            if (procMach != IMAGE_FILE_MACHINE_UNKNOWN) return "x86";
            return (nativeMach == IMAGE_FILE_MACHINE_AMD64) ? "x64"
                : (nativeMach == IMAGE_FILE_MACHINE_ARM64 ? "ARM64" : "x86");
        }
    }
    BOOL wow64 = FALSE;
    if (IsWow64Process(hProc, &wow64)) {
        return wow64 ? "x86" : "x64";
    }
    return "x64";
}

bool queryProcessBasic(DWORD pid, std::string *imagePath, int64_t *startTicks, std::string *arch,
                       double *privMB, double *wsMB, int *handles, int *gdi, int *user, double *cpuSec)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!h) h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;

    if (imagePath) {
        wchar_t buf[MAX_PATH * 4]{};
        DWORD sz = static_cast<DWORD>(std::size(buf));
        if (QueryFullProcessImageNameW(h, 0, buf, &sz)) {
            *imagePath = wideToUtf8(buf, static_cast<int>(sz));
        }
    }
    FILETIME ftCreate{}, ftExit{}, ftKernel{}, ftUser{};
    if (GetProcessTimes(h, &ftCreate, &ftExit, &ftKernel, &ftUser)) {
        if (startTicks) {
            ULARGE_INTEGER ui{};
            ui.LowPart = ftCreate.dwLowDateTime;
            ui.HighPart = ftCreate.dwHighDateTime;
            *startTicks = static_cast<int64_t>(ui.QuadPart);
        }
        if (cpuSec) {
            ULARGE_INTEGER k{}, u{};
            k.LowPart = ftKernel.dwLowDateTime; k.HighPart = ftKernel.dwHighDateTime;
            u.LowPart = ftUser.dwLowDateTime; u.HighPart = ftUser.dwHighDateTime;
            *cpuSec = static_cast<double>(k.QuadPart + u.QuadPart) / 1e7;
        }
    }
    if (arch) *arch = queryProcessArch(h);

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc), sizeof(pmc))) {
        if (privMB) *privMB = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
        if (wsMB) *wsMB = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    if (handles) {
        DWORD hc = 0;
        *handles = GetProcessHandleCount(h, &hc) ? static_cast<int>(hc) : -1;
    }
    if (gdi) {
        DWORD g = GetGuiResources(h, GR_GDIOBJECTS);
        *gdi = (g == 0 && GetLastError() != 0) ? -1 : static_cast<int>(g);
    }
    if (user) {
        DWORD u = GetGuiResources(h, GR_USEROBJECTS);
        *user = (u == 0 && GetLastError() != 0) ? -1 : static_cast<int>(u);
    }
    CloseHandle(h);
    return true;
}

int countProcessThreads(DWORD pid)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    int cnt = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == pid) ++cnt;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return cnt;
}

// ===== Dynamic PDH GPU VRAM Sampler =====
class GpuSampler
{
public:
    GpuSampler() { init(); }
    ~GpuSampler() { close(); }

    void sampleForPid(DWORD pid, double *dedicatedMB, double *sharedMB)
    {
        *dedicatedMB = -1.0;
        *sharedMB = -1.0;
        if (!m_ok || !m_fnCollect || !m_fnGetArr) return;
        if (m_fnCollect(m_query) != 0) return;

        auto sumCounter = [&](void *counter) -> double {
            if (!counter) return -1.0;
            DWORD bufSz = 0, itemCount = 0;
            constexpr DWORD PDH_FMT_LARGE = 0x00000400;
            constexpr DWORD PDH_MORE_DATA = 0x800007D2;
            LONG st = m_fnGetArr(counter, PDH_FMT_LARGE, &bufSz, &itemCount, nullptr);
            if (st != static_cast<LONG>(PDH_MORE_DATA) || bufSz == 0) return -1.0;
            std::vector<uint8_t> buf(bufSz);
            if (m_fnGetArr(counter, PDH_FMT_LARGE, &bufSz, &itemCount, buf.data()) != 0) return -1.0;

            struct PdhItem {
                LPWSTR szName;
                DWORD CStatus;
                LONGLONG largeValue;
            };
            const auto *items = reinterpret_cast<const PdhItem *>(buf.data());
            int64_t total = 0;
            bool matched = false;
            wchar_t pat[32];
            std::swprintf(pat, std::size(pat), L"pid_%lu_", pid);
            for (DWORD i = 0; i < itemCount; ++i) {
                if (items[i].CStatus != 0 || !items[i].szName) continue;
                if (wcsstr(items[i].szName, pat) != nullptr) {
                    if (items[i].largeValue > 0) total += items[i].largeValue;
                    matched = true;
                }
            }
            return matched ? static_cast<double>(total) / (1024.0 * 1024.0) : -1.0;
        };

        *dedicatedMB = sumCounter(m_ded);
        *sharedMB = sumCounter(m_shr);
    }

private:
    using FnOpen = LONG (WINAPI *)(LPCWSTR, DWORD_PTR, void **);
    using FnAdd = LONG (WINAPI *)(void *, LPCWSTR, DWORD_PTR, void **);
    using FnCollect = LONG (WINAPI *)(void *);
    using FnGetArr = LONG (WINAPI *)(void *, DWORD, DWORD *, DWORD *, void *);
    using FnClose = LONG (WINAPI *)(void *);

    void init()
    {
        m_dll = LoadLibraryW(L"pdh.dll");
        if (!m_dll) return;
        auto fnOpen = reinterpret_cast<FnOpen>(GetProcAddress(m_dll, "PdhOpenQueryW"));
        auto fnAdd = reinterpret_cast<FnAdd>(GetProcAddress(m_dll, "PdhAddEnglishCounterW"));
        m_fnCollect = reinterpret_cast<FnCollect>(GetProcAddress(m_dll, "PdhCollectQueryData"));
        m_fnGetArr = reinterpret_cast<FnGetArr>(GetProcAddress(m_dll, "PdhGetFormattedCounterArrayW"));
        m_fnClose = reinterpret_cast<FnClose>(GetProcAddress(m_dll, "PdhCloseQuery"));
        if (!fnOpen || !fnAdd || !m_fnCollect || !m_fnGetArr || !m_fnClose) return;
        if (fnOpen(nullptr, 0, &m_query) != 0) return;
        fnAdd(m_query, L"\\GPU Process Memory(*)\\Dedicated Usage", 0, &m_ded);
        fnAdd(m_query, L"\\GPU Process Memory(*)\\Shared Usage", 0, &m_shr);
        if (m_ded || m_shr) {
            m_fnCollect(m_query);
            m_ok = true;
        }
    }

    void close()
    {
        if (m_query && m_fnClose) m_fnClose(m_query);
        m_query = nullptr;
        if (m_dll) FreeLibrary(m_dll);
        m_dll = nullptr;
    }

    HMODULE m_dll = nullptr;
    void *m_query = nullptr;
    void *m_ded = nullptr;
    void *m_shr = nullptr;
    FnCollect m_fnCollect = nullptr;
    FnGetArr m_fnGetArr = nullptr;
    FnClose m_fnClose = nullptr;
    bool m_ok = false;
};

// ===== Mode 1: Fast Win32 Process Enumeration =====
int runEnumProcesses(const std::wstring &highlightDir, const std::wstring &outPath)
{
    EnumWinCtx winCtx;
    EnumWindows(enumWindowsProc, reinterpret_cast<LPARAM>(&winCtx));

    std::string hlNorm = toLowerAscii(wideToUtf8(highlightDir));
    while (!hlNorm.empty() && (hlNorm.back() == '\\' || hlNorm.back() == '/')) hlNorm.pop_back();
    std::replace(hlNorm.begin(), hlNorm.end(), '/', '\\');

    // Count threads in one pass
    std::unordered_map<DWORD, int> threadCounts;
    HANDLE tSnap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (tSnap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        if (Thread32First(tSnap, &te)) {
            do { ++threadCounts[te.th32OwnerProcessID]; } while (Thread32Next(tSnap, &te));
        }
        CloseHandle(tSnap);
    }

    const DWORD selfPid = GetCurrentProcessId();
    HANDLE pSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (pSnap == INVALID_HANDLE_VALUE) return 1;

    std::string js;
    js.reserve(65536);
    js += "{\"processes\":[";
    bool first = true;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(pSnap, &pe)) {
        do {
            if (pe.th32ProcessID == 0 || pe.th32ProcessID == 4 || pe.th32ProcessID == selfPid) continue;
            std::string imgPath, arch = "x64";
            int64_t startTicks = 0;
            double privMB = 0.0, wsMB = 0.0, cpuSec = 0.0;
            int handles = -1, gdi = -1, user = -1;
            queryProcessBasic(pe.th32ProcessID, &imgPath, &startTicks, &arch, &privMB, &wsMB, &handles, &gdi, &user, &cpuSec);
            DWORD sessId = 0;
            int sessionInt = ProcessIdToSessionId(pe.th32ProcessID, &sessId) ? static_cast<int>(sessId) : -1;
            const std::string name = wideToUtf8(pe.szExeFile);
            const auto winIt = winCtx.titles.find(pe.th32ProcessID);
            const std::string title = (winIt != winCtx.titles.end()) ? winIt->second : std::string();
            const int threads = threadCounts.count(pe.th32ProcessID) ? threadCounts[pe.th32ProcessID] : static_cast<int>(pe.cntThreads);

            bool inShare = false;
            if (!hlNorm.empty() && !imgPath.empty()) {
                std::string lowImg = toLowerAscii(imgPath);
                std::replace(lowImg.begin(), lowImg.end(), '/', '\\');
                if (lowImg.rfind(hlNorm + "\\", 0) == 0) inShare = true;
            }

            if (!first) js.push_back(',');
            first = false;
            char numBuf[128];
            js += "{\"pid\":"; js += std::to_string(pe.th32ProcessID);
            js += ",\"name\":\""; js += jsonEscape(name);
            js += "\",\"imagePath\":\""; js += jsonEscape(imgPath);
            js += "\",\"arch\":\""; js += jsonEscape(arch);
            js += "\",\"sessionId\":"; js += std::to_string(sessionInt);
            js += ",\"windowTitle\":\""; js += jsonEscape(title);
            js += "\",\"startTimeTicks\":\""; js += std::to_string(startTicks);
            std::snprintf(numBuf, sizeof(numBuf), "\",\"privateMB\":%.2f,\"wsMB\":%.2f", privMB, wsMB);
            js += numBuf;
            js += ",\"handles\":"; js += std::to_string(handles);
            js += ",\"threads\":"; js += std::to_string(threads);
            js += ",\"gdi\":"; js += std::to_string(gdi);
            js += ",\"user\":"; js += std::to_string(user);
            js += ",\"inShareDir\":"; js += (inShare ? "true" : "false");
            js += "}";
        } while (Process32NextW(pSnap, &pe));
    }
    CloseHandle(pSnap);
    js += "]}";

    if (!outPath.empty()) {
        return writeFileAtomicUtf8(outPath, js) ? 0 : 2;
    }
    std::fwrite(js.data(), 1, js.size(), stdout);
    std::fflush(stdout);
    return 0;
}

// ===== Layer 1 Capture (VirtualQueryEx + Thread->Module + RSDS Modules) =====
std::string captureLayer1Json(DWORD pid)
{
    HANDLE hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!hProc) {
        return "{\"ok\":false,\"error\":\"OpenProcess failed\",\"pid\":" + std::to_string(pid) + "}";
    }

    const auto mods = enumerateProcessModules(hProc, true);
    uint64_t privSmall = 0, privLarge = 0, mapped = 0, image = 0, reserve = 0;
    int privLargeCount = 0;

    struct LargeReg { uint64_t base; uint64_t sz; uint32_t prot; };
    std::vector<LargeReg> largeRegs;
    std::map<std::string, std::pair<uint64_t, int>> mappedFiles;

    uint8_t *addr = nullptr;
    MEMORY_BASIC_INFORMATION mbi{};
    while (VirtualQueryEx(hProc, addr, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const uint64_t sz = static_cast<uint64_t>(mbi.RegionSize);
        if (mbi.State == MEM_COMMIT) {
            if (mbi.Type == MEM_PRIVATE) {
                if (sz >= 1024ULL * 1024ULL) {
                    privLarge += sz;
                    ++privLargeCount;
                    largeRegs.push_back({reinterpret_cast<uint64_t>(mbi.BaseAddress), sz, mbi.Protect});
                } else {
                    privSmall += sz;
                }
            } else if (mbi.Type == MEM_MAPPED) {
                mapped += sz;
                wchar_t fbuf[MAX_PATH * 2]{};
                DWORD fn = GetMappedFileNameW(hProc, mbi.BaseAddress, fbuf, static_cast<DWORD>(std::size(fbuf)));
                std::string mname = (fn > 0) ? leafNameUtf8(wideToUtf8(fbuf, static_cast<int>(fn))) : "[Anonymous Mapping]";
                auto &entry = mappedFiles[mname];
                entry.first += sz;
                entry.second += 1;
            } else if (mbi.Type == MEM_IMAGE) {
                image += sz;
            }
        } else if (mbi.State == MEM_RESERVE) {
            reserve += sz;
        }
        uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= reinterpret_cast<uintptr_t>(addr)) break;
        addr = reinterpret_cast<uint8_t *>(next);
    }

    // Thread start-address -> module attribution
    using FnNtQueryInfoThread = NTSTATUS (NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static auto fnNtQit = reinterpret_cast<FnNtQueryInfoThread>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    std::map<std::string, int> threadsByMod;
    int totalThreads = 0;
    HANDLE tSnap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (tSnap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        if (Thread32First(tSnap, &te)) {
            do {
                if (te.th32OwnerProcessID != pid) continue;
                ++totalThreads;
                std::string modName = "[Unknown]";
                if (fnNtQit) {
                    HANDLE hTh = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
                    if (hTh) {
                        void *startAddr = nullptr;
                        if (fnNtQit(hTh, 9 /*ThreadQuerySetWin32StartAddress*/, &startAddr, sizeof(startAddr), nullptr) == 0 && startAddr) {
                            int mi = findModuleForAddress(mods, reinterpret_cast<uint64_t>(startAddr), nullptr);
                            if (mi >= 0) modName = mods[mi].name;
                        }
                        CloseHandle(hTh);
                    }
                }
                ++threadsByMod[modName];
            } while (Thread32Next(tSnap, &te));
        }
        CloseHandle(tSnap);
    }
    CloseHandle(hProc);

    std::sort(largeRegs.begin(), largeRegs.end(), [](const LargeReg &a, const LargeReg &b) { return a.sz > b.sz; });
    if (largeRegs.size() > 15) largeRegs.resize(15);

    std::vector<std::pair<std::string, std::pair<uint64_t, int>>> mappedVec(mappedFiles.begin(), mappedFiles.end());
    std::sort(mappedVec.begin(), mappedVec.end(), [](const auto &a, const auto &b) { return a.second.first > b.second.first; });
    if (mappedVec.size() > 15) mappedVec.resize(15);

    std::vector<std::pair<std::string, int>> threadVec(threadsByMod.begin(), threadsByMod.end());
    std::sort(threadVec.begin(), threadVec.end(), [](const auto &a, const auto &b) { return a.second > b.second; });

    auto toMB = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    char num[512];
    std::snprintf(num, sizeof(num),
                  "{\"ok\":true,\"ts\":\"%s\",\"pid\":%lu,\"privateTotalMB\":%.2f,\"privateSmallMB\":%.2f,"
                  "\"privateLargeMB\":%.2f,\"privateLargeCount\":%d,\"mappedMB\":%.2f,\"imageMB\":%.2f,"
                  "\"reserveMB\":%.2f,\"moduleCount\":%zu,\"totalThreads\":%d",
                  formatLocalNow().c_str(), pid, toMB(privSmall + privLarge), toMB(privSmall),
                  toMB(privLarge), privLargeCount, toMB(mapped), toMB(image), toMB(reserve),
                  mods.size(), totalThreads);
    std::string js(num);

    js += ",\"threadsByModule\":[";
    for (size_t i = 0; i < threadVec.size(); ++i) {
        if (i) js.push_back(',');
        js += "{\"module\":\""; js += jsonEscape(threadVec[i].first);
        js += "\",\"count\":"; js += std::to_string(threadVec[i].second); js += "}";
    }
    js += "],\"topLargePrivate\":[";
    for (size_t i = 0; i < largeRegs.size(); ++i) {
        if (i) js.push_back(',');
        char rbuf[128];
        std::snprintf(rbuf, sizeof(rbuf), "{\"base\":\"0x%llX\",\"sizeMB\":%.2f,\"protect\":\"0x%X\"}",
                      static_cast<unsigned long long>(largeRegs[i].base), toMB(largeRegs[i].sz), largeRegs[i].prot);
        js += rbuf;
    }
    js += "],\"topMappedFiles\":[";
    for (size_t i = 0; i < mappedVec.size(); ++i) {
        if (i) js.push_back(',');
        char mbuf[64];
        std::snprintf(mbuf, sizeof(mbuf), "%.2f", toMB(mappedVec[i].second.first));
        js += "{\"name\":\""; js += jsonEscape(mappedVec[i].first);
        js += "\",\"sizeMB\":"; js += mbuf;
        js += ",\"regions\":"; js += std::to_string(mappedVec[i].second.second); js += "}";
    }
    js += "]}";
    return js;
}

// ===== Zero-Intrusion Real-Time Dual-Source ETW Engine =====
class LiveEtwTracer
{
public:
    ~LiveEtwTracer() { stop(); }

    bool start(DWORD targetPid, std::string *errOut)
    {
        stop();
        cleanupOrphanSessions(targetPid);
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        m_qpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 10000000LL;
        m_targetPid = targetPid;
        m_running.store(true);
        m_allocEvents.store(0);
        m_freeEvents.store(0);
        m_lostEvents.store(0);
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_liveAllocs.clear();
            m_stackIds.clear();
            m_stacks.clear();
            m_pendingByTid.clear();
        }

        // Session 1: Real-time System Logger for VirtualAlloc + StackWalk (Windows 10/11 isolated session!)
        wchar_t sname[128];
        std::swprintf(sname, std::size(sname), L"RRS_MemMon_VA_%lu", targetPid);
        m_vaSessionName = sname;

        const size_t propsSize = sizeof(EVENT_TRACE_PROPERTIES) + 512;
        std::vector<uint8_t> propsBuf(propsSize, 0);
        auto *props = reinterpret_cast<EVENT_TRACE_PROPERTIES *>(propsBuf.data());
        props->Wnode.BufferSize = static_cast<ULONG>(propsSize);
        props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        props->Wnode.ClientContext = 1; // QPC
        props->BufferSize = 128;        // 128 KB per buffer
        props->MinimumBuffers = 16;
        props->MaximumBuffers = 64;
        props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
        props->EnableFlags = EVENT_TRACE_FLAG_VIRTUAL_ALLOC;
        props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

        // Stop any stale session with same name
        ControlTraceW(0, m_vaSessionName.c_str(), props, EVENT_TRACE_CONTROL_STOP);
        std::memset(propsBuf.data(), 0, propsSize);
        props->Wnode.BufferSize = static_cast<ULONG>(propsSize);
        props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        props->Wnode.ClientContext = 1;
        props->BufferSize = 128;
        props->MinimumBuffers = 16;
        props->MaximumBuffers = 64;
        props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
        props->EnableFlags = EVENT_TRACE_FLAG_VIRTUAL_ALLOC;
        props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

        ULONG st = StartTraceW(&m_vaSessionHandle, m_vaSessionName.c_str(), props);
        if (st != ERROR_SUCCESS) {
            if (errOut) {
                char buf[160];
                std::snprintf(buf, sizeof(buf), "StartTraceW (VirtualAlloc ETW) failed: Win32=%lu (requires Administrator)", st);
                *errOut = buf;
            }
            m_running.store(false);
            return false;
        }

        // Request kernel+user call stacks specifically for VirtualAlloc (PageFault_V2 opcode 98)
        CLASSIC_EVENT_ID stackEvent{};
        stackEvent.EventGuid = kPageFaultGuid;
        stackEvent.Type = kOpVirtualAlloc;
        TraceSetInformation(m_vaSessionHandle, TraceStackTracingInfo, &stackEvent, sizeof(stackEvent));

        // Session 2: User-mode Heap ETW session filtered by TargetPid (best-effort; complements VirtualAlloc)
        wchar_t hname[128];
        std::swprintf(hname, std::size(hname), L"RRS_MemMon_Heap_%lu", targetPid);
        m_heapSessionName = hname;
        std::vector<uint8_t> hPropsBuf(propsSize, 0);
        auto *hProps = reinterpret_cast<EVENT_TRACE_PROPERTIES *>(hPropsBuf.data());
        hProps->Wnode.BufferSize = static_cast<ULONG>(propsSize);
        hProps->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        hProps->Wnode.ClientContext = 1;
        hProps->BufferSize = 128;
        hProps->MinimumBuffers = 16;
        hProps->MaximumBuffers = 64;
        hProps->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        hProps->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        ControlTraceW(0, m_heapSessionName.c_str(), hProps, EVENT_TRACE_CONTROL_STOP);
        std::memset(hPropsBuf.data(), 0, propsSize);
        hProps->Wnode.BufferSize = static_cast<ULONG>(propsSize);
        hProps->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        hProps->Wnode.ClientContext = 1;
        hProps->BufferSize = 128;
        hProps->MinimumBuffers = 16;
        hProps->MaximumBuffers = 64;
        hProps->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        hProps->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

        if (StartTraceW(&m_heapSessionHandle, m_heapSessionName.c_str(), hProps) == ERROR_SUCCESS) {
            ENABLE_TRACE_PARAMETERS params{};
            params.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
            params.EnableProperty = EVENT_ENABLE_PROPERTY_STACK_TRACE;
            EVENT_FILTER_DESCRIPTOR filterDesc{};
            ULONG pidVal = targetPid;
            filterDesc.Ptr = reinterpret_cast<ULONGLONG>(&pidVal);
            filterDesc.Size = sizeof(pidVal);
            filterDesc.Type = EVENT_FILTER_TYPE_PID;
            params.EnableFilterDesc = &filterDesc;
            params.FilterDescCount = 1;
            EnableTraceEx2(m_heapSessionHandle, &kHeapTraceGuid, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                           TRACE_LEVEL_VERBOSE, 0xFFFFFFFFFFFFFFFFULL, 0, 0, &params);
        }

        // Open real-time consumer threads
        m_vaThread = std::thread([this]() { consumeSession(m_vaSessionName, &m_vaTraceHandle); });
        if (m_heapSessionHandle) {
            m_heapThread = std::thread([this]() { consumeSession(m_heapSessionName, &m_heapTraceHandle); });
        }
        return true;
    }

    void stop()
    {
        m_running.store(false);
        auto stopOne = [](TRACEHANDLE &sessionH, std::atomic<TRACEHANDLE> &traceH, const std::wstring &name, std::thread &th) {
            const TRACEHANDLE thVal = traceH.exchange(INVALID_PROCESSTRACE_HANDLE);
            if (thVal != INVALID_PROCESSTRACE_HANDLE && thVal != 0) {
                CloseTrace(thVal);
            }
            if (!name.empty()) {
                std::vector<uint8_t> buf(sizeof(EVENT_TRACE_PROPERTIES) + 512, 0);
                auto *p = reinterpret_cast<EVENT_TRACE_PROPERTIES *>(buf.data());
                p->Wnode.BufferSize = static_cast<ULONG>(buf.size());
                p->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
                ControlTraceW(sessionH, name.c_str(), p, EVENT_TRACE_CONTROL_STOP);
            }
            sessionH = 0;
            if (th.joinable()) th.join();
        };
        stopOne(m_vaSessionHandle, m_vaTraceHandle, m_vaSessionName, m_vaThread);
        stopOne(m_heapSessionHandle, m_heapTraceHandle, m_heapSessionName, m_heapThread);
    }

    bool isRunning() const { return m_running.load(); }

    void setBaseline(HANDLE hProc = nullptr)
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (hProc) reconcileVirtualAllocsLocked(hProc);
        for (auto &s : m_stacks) {
            s.baseBytes = s.liveBytes;
            s.baseCount = s.liveCount;
        }
    }

    std::string buildSnapshotJson(HANDLE hProc)
    {
        const auto mods = hProc ? enumerateProcessModules(hProc, true) : std::vector<ModuleInfo>{};

        std::vector<EtwStackAgg> snap;
        int64_t totalLiveBytes = 0, totalLiveCount = 0, totalDeltaBytes = 0, totalDeltaCount = 0;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (hProc) reconcileVirtualAllocsLocked(hProc);
            snap.reserve(m_stacks.size());
            for (const auto &s : m_stacks) {
                const int64_t dB = s.liveBytes - s.baseBytes;
                const int64_t dC = s.liveCount - s.baseCount;
                totalLiveBytes += s.liveBytes;
                totalLiveCount += s.liveCount;
                totalDeltaBytes += dB;
                totalDeltaCount += dC;
                if (dB > 0 || s.liveBytes > 0) snap.push_back(s);
            }
        }

        std::sort(snap.begin(), snap.end(), [](const EtwStackAgg &a, const EtwStackAgg &b) {
            const int64_t da = a.liveBytes - a.baseBytes;
            const int64_t db = b.liveBytes - b.baseBytes;
            if (da != db) return da > db;
            return a.liveBytes > b.liveBytes;
        });
        if (snap.size() > 80) snap.resize(80);

        const uint64_t nowMs = GetTickCount64();
        std::string js;
        js.reserve(32768);
        js += "{\"engine\":\"ETW\",\"pid\":"; js += std::to_string(m_targetPid);
        js += ",\"time\":\""; js += formatLocalNow();
        js += "\",\"sample_bytes\":0,\"total_alloc_events\":"; js += std::to_string(m_allocEvents.load());
        js += ",\"total_free_events\":"; js += std::to_string(m_freeEvents.load());
        js += ",\"lost_events\":"; js += std::to_string(m_lostEvents.load());
        js += ",\"total_live_bytes\":"; js += std::to_string(totalLiveBytes);
        js += ",\"total_live_count\":"; js += std::to_string(totalLiveCount);
        js += ",\"total_delta_bytes\":"; js += std::to_string(totalDeltaBytes);
        js += ",\"total_delta_count\":"; js += std::to_string(totalDeltaCount);
        js += ",\"modules\":[";
        for (size_t i = 0; i < mods.size(); ++i) {
            if (i) js.push_back(',');
            js += "{\"name\":\""; js += jsonEscape(mods[i].name);
            js += "\",\"path\":\""; js += jsonEscape(mods[i].fullPath);
            js += "\",\"base\":"; js += std::to_string(mods[i].baseAddress);
            js += ",\"size\":"; js += std::to_string(mods[i].size);
            js += ",\"pdb\":\""; js += jsonEscape(mods[i].pdbName);
            js += "\",\"guid_age\":\""; js += jsonEscape(mods[i].guidAge);
            js += "\",\"file_version\":\""; js += jsonEscape(mods[i].fileVersion);
            js += "\",\"pe_timestamp\":\""; js += jsonEscape(mods[i].peTimestamp);
            js += "\",\"file_mtime\":\""; js += jsonEscape(mods[i].fileMtime);
            js += "\",\"file_size\":"; js += std::to_string(mods[i].fileSize);
            js += "}";
        }
        js += "],\"stacks\":[";
        for (size_t i = 0; i < snap.size(); ++i) {
            const auto &s = snap[i];
            const int64_t dB = s.liveBytes - s.baseBytes;
            const int64_t dC = s.liveCount - s.baseCount;
            const int64_t ageSec = (nowMs >= s.oldestTickMs) ? static_cast<int64_t>((nowMs - s.oldestTickMs) / 1000) : 0;
            if (i) js.push_back(',');
            js += "{\"kind\":\""; js += s.kind;
            js += "\",\"live_bytes\":"; js += std::to_string(s.liveBytes);
            js += ",\"live_count\":"; js += std::to_string(s.liveCount);
            js += ",\"delta_bytes\":"; js += std::to_string(dB);
            js += ",\"delta_count\":"; js += std::to_string(dC);
            js += ",\"age_sec\":"; js += std::to_string(ageSec);
            js += ",\"frames\":[";
            for (size_t f = 0; f < s.frames.size(); ++f) {
                if (f) js.push_back(',');
                uint64_t rva = 0;
                const int mi = findModuleForAddress(mods, s.frames[f], &rva);
                js += "["; js += std::to_string(mi); js += ","; js += std::to_string(mi >= 0 ? rva : s.frames[f]); js += "]";
            }
            js += "]}";
        }
        js += "]}";
        return js;
    }

private:
    struct EtwStackAgg
    {
        std::string kind;
        std::vector<uint64_t> frames;
        int64_t liveBytes = 0;
        int64_t liveCount = 0;
        int64_t baseBytes = 0;
        int64_t baseCount = 0;
        uint64_t oldestTickMs = 0;
    };

    struct PendingAlloc
    {
        uint64_t addr = 0;
        uint64_t size = 0;
        uint64_t tickMs = 0;
        int64_t eventTime = 0;
        std::string kind;
    };

    // Sweep stale RRS_MemMon_* ETW sessions left behind by dead PIDs so Windows's 8-SystemLogger quota is never exhausted
    static void cleanupOrphanSessions(DWORD skipPid)
    {
        constexpr ULONG kMaxSessions = 64;
        const size_t propsSize = sizeof(EVENT_TRACE_PROPERTIES) + 512;
        std::vector<std::vector<uint8_t>> storage(kMaxSessions, std::vector<uint8_t>(propsSize, 0));
        std::vector<PEVENT_TRACE_PROPERTIES> ptrs(kMaxSessions);
        for (ULONG i = 0; i < kMaxSessions; ++i) {
            auto *p = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(storage[i].data());
            p->Wnode.BufferSize = static_cast<ULONG>(propsSize);
            p->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
            p->LogFileNameOffset = sizeof(EVENT_TRACE_PROPERTIES) + 256;
            ptrs[i] = p;
        }
        ULONG count = 0;
        if (QueryAllTracesW(ptrs.data(), kMaxSessions, &count) != ERROR_SUCCESS) return;
        for (ULONG i = 0; i < count; ++i) {
            if (ptrs[i]->LoggerNameOffset == 0) continue;
            const wchar_t *name = reinterpret_cast<const wchar_t *>(storage[i].data() + ptrs[i]->LoggerNameOffset);
            const std::wstring wname(name);
            DWORD pid = 0;
            if (wname.rfind(L"RRS_MemMon_VA_", 0) == 0) {
                pid = static_cast<DWORD>(std::wcstoul(wname.c_str() + 14, nullptr, 10));
            } else if (wname.rfind(L"RRS_MemMon_Heap_", 0) == 0) {
                pid = static_cast<DWORD>(std::wcstoul(wname.c_str() + 16, nullptr, 10));
            } else {
                continue;
            }
            if (pid == 0 || pid == skipPid) continue;
            bool pidAlive = false;
            if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                DWORD ec = 0;
                pidAlive = (GetExitCodeProcess(h, &ec) && ec == STILL_ACTIVE);
                CloseHandle(h);
            }
            if (!pidAlive) {
                std::vector<uint8_t> stopBuf(propsSize, 0);
                auto *sp = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(stopBuf.data());
                sp->Wnode.BufferSize = static_cast<ULONG>(propsSize);
                sp->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
                ControlTraceW(0, wname.c_str(), sp, EVENT_TRACE_CONTROL_STOP);
            }
        }
    }

    struct LiveEntry
    {
        uint64_t size = 0;
        uint32_t stackId = 0;
        bool isVirtualAlloc = false;
    };

    static void WINAPI eventCallback(PEVENT_RECORD ev)
    {
        auto *self = reinterpret_cast<LiveEtwTracer *>(ev->UserContext);
        if (self) self->onEvent(ev);
    }

    static ULONG WINAPI bufferCallback(PEVENT_TRACE_LOGFILEW log)
    {
        auto *self = reinterpret_cast<LiveEtwTracer *>(log->Context);
        if (!self || !self->m_running.load()) return FALSE;
        if (log->EventsLost > 0) self->m_lostEvents.store(log->EventsLost);
        return TRUE;
    }

    void consumeSession(const std::wstring &name, std::atomic<TRACEHANDLE> *outHandle)
    {
        EVENT_TRACE_LOGFILEW log{};
        log.LoggerName = const_cast<LPWSTR>(name.c_str());
        log.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
        log.EventRecordCallback = &LiveEtwTracer::eventCallback;
        log.BufferCallback = &LiveEtwTracer::bufferCallback;
        log.Context = this;
        TRACEHANDLE h = OpenTraceW(&log);
        if (h == INVALID_PROCESSTRACE_HANDLE) return;
        outHandle->store(h);
        ProcessTrace(&h, 1, nullptr, nullptr);
    }

    void eraseLiveItLocked(std::map<uint64_t, LiveEntry>::iterator it)
    {
        auto &s = m_stacks[it->second.stackId];
        s.liveBytes = (std::max<int64_t>)(0, s.liveBytes - static_cast<int64_t>(it->second.size));
        s.liveCount = (std::max<int64_t>)(0, s.liveCount - 1);
        m_liveAllocs.erase(it);
    }

    void commitAllocLocked(uint64_t addr, uint64_t size, const std::string &kind, const std::vector<uint64_t> &frames)
    {
        if (addr == 0 || size == 0) return;
        const bool isVa = (kind == "VirtualAlloc");
        if (isVa) {
            // Deduplicate overlapping MEM_RESERVE + MEM_COMMIT or reused virtual ranges
            const uint64_t endAddr = (UINT64_MAX - addr < size) ? UINT64_MAX : (addr + size);
            auto it = m_liveAllocs.lower_bound(addr);
            if (it != m_liveAllocs.begin()) {
                auto prev = std::prev(it);
                if (prev->second.isVirtualAlloc && prev->first + prev->second.size > addr) {
                    eraseLiveItLocked(prev);
                }
            }
            while (it != m_liveAllocs.end() && it->first < endAddr) {
                auto cur = it++;
                if (cur->second.isVirtualAlloc) eraseLiveItLocked(cur);
            }
        } else {
            auto oldIt = m_liveAllocs.find(addr);
            if (oldIt != m_liveAllocs.end()) eraseLiveItLocked(oldIt);
        }

        // Build compact stack key
        std::string key = kind;
        for (uint64_t ip : frames) {
            char b[20];
            std::snprintf(b, sizeof(b), "|%llX", static_cast<unsigned long long>(ip));
            key += b;
        }

        uint32_t sid = 0;
        auto it = m_stackIds.find(key);
        if (it == m_stackIds.end()) {
            sid = static_cast<uint32_t>(m_stacks.size());
            m_stackIds.emplace(key, sid);
            EtwStackAgg agg;
            agg.kind = kind;
            agg.frames = frames;
            agg.oldestTickMs = GetTickCount64();
            m_stacks.push_back(std::move(agg));
        } else {
            sid = it->second;
        }
        auto &agg = m_stacks[sid];
        agg.liveBytes += static_cast<int64_t>(size);
        agg.liveCount += 1;
        m_liveAllocs[addr] = {size, sid, isVa};
    }

    void commitFreeLocked(uint64_t addr)
    {
        auto it = m_liveAllocs.find(addr);
        if (it != m_liveAllocs.end()) eraseLiveItLocked(it);
    }

    void commitFreeRangeLocked(uint64_t baseAddr, uint64_t regionSz)
    {
        if (baseAddr == 0) return;
        if (regionSz == 0) {
            commitFreeLocked(baseAddr);
            return;
        }
        const uint64_t endAddr = (UINT64_MAX - baseAddr < regionSz) ? UINT64_MAX : (baseAddr + regionSz);
        auto it = m_liveAllocs.lower_bound(baseAddr);
        if (it != m_liveAllocs.begin()) {
            auto prev = std::prev(it);
            if (prev->second.isVirtualAlloc && prev->first + prev->second.size > baseAddr) {
                eraseLiveItLocked(prev);
            }
        }
        while (it != m_liveAllocs.end() && it->first < endAddr) {
            auto cur = it++;
            if (cur->second.isVirtualAlloc) eraseLiveItLocked(cur);
        }
    }

    // Reconcile tracked ETW VirtualAlloc regions against real OS VirtualQueryEx page state.
    // Eliminates phantom/stale entries whose free happened via MEM_RELEASE subrange, Unmap, or D3D/driver teardown.
    void reconcileVirtualAllocsLocked(HANDLE hProc)
    {
        if (!hProc || m_liveAllocs.empty()) return;
        for (auto it = m_liveAllocs.begin(); it != m_liveAllocs.end(); ) {
            auto cur = it++;
            if (!cur->second.isVirtualAlloc) continue;
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQueryEx(hProc, reinterpret_cast<LPCVOID>(cur->first), &mbi, sizeof(mbi)) == 0
                || mbi.State != MEM_COMMIT) {
                eraseLiveItLocked(cur);
            }
        }
    }

    void onEvent(PEVENT_RECORD ev)
    {
        if (!ev || !m_running.load()) return;
        const GUID &g = ev->EventHeader.ProviderId;
        const uint8_t op = ev->EventHeader.EventDescriptor.Opcode;
        const auto *data = static_cast<const uint8_t *>(ev->UserData);
        const uint16_t len = ev->UserDataLength;

        // 1. Kernel VirtualAlloc / VirtualFree (PageFault_V2)
        if (IsEqualGUID(g, kPageFaultGuid)) {
            if (ev->EventHeader.ProcessId != m_targetPid || !data || len < 16) return;
            uint64_t baseAddr = 0, regionSz = 0;
            std::memcpy(&baseAddr, data, 8);
            std::memcpy(&regionSz, data + 8, 8);
            if (op == kOpVirtualAlloc) {
                m_allocEvents.fetch_add(1, std::memory_order_relaxed);
                const uint64_t nowMs = GetTickCount64();
                std::lock_guard<std::mutex> lk(m_mutex);
                if (m_pendingByTid.size() > 128) {
                    for (auto it = m_pendingByTid.begin(); it != m_pendingByTid.end(); ) {
                        if (nowMs > it->second.tickMs && (nowMs - it->second.tickMs) > 1000ULL) it = m_pendingByTid.erase(it);
                        else ++it;
                    }
                }
                // Stash pending so the immediately following StackWalk_Event attaches user frames
                m_pendingByTid[ev->EventHeader.ThreadId] = {baseAddr, regionSz, nowMs, ev->EventHeader.TimeStamp.QuadPart, "VirtualAlloc"};
            } else if (op == kOpVirtualFree) {
                m_freeEvents.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lk(m_mutex);
                commitFreeRangeLocked(baseAddr, regionSz);
            }
            return;
        }

        // 2. Kernel StackWalk_Event (pairs with pending VirtualAlloc on same PID+TID)
        if (IsEqualGUID(g, kStackWalkGuid) && op == kOpStackWalk) {
            if (!data || len < 24) return;
            // Layout on x64: EventTimeStamp(8) + StackProcess(4) + StackThread(4) + Stack1..N (8 bytes each)
            uint32_t stackPid = 0, stackTid = 0;
            std::memcpy(&stackPid, data + 8, 4);
            std::memcpy(&stackTid, data + 12, 4);
            if (stackPid != m_targetPid) return;
            std::lock_guard<std::mutex> lk(m_mutex);
            auto pit = m_pendingByTid.find(stackTid);
            if (pit == m_pendingByTid.end()) return;
            PendingAlloc pa = pit->second;
            m_pendingByTid.erase(pit);

            // Guard against mis-pairing an unrelated StackWalk with a stale pending VirtualAlloc (> 50ms apart)
            // Note: compare EventHeader.TimeStamp on both events (same ClientContext=1 QPC scale).
            const int64_t maxGapTicks = (std::max<int64_t>)(1, m_qpcFreq / 20);
            if (pa.eventTime > 0 && std::llabs(ev->EventHeader.TimeStamp.QuadPart - pa.eventTime) > maxGapTicks) {
                return;
            }

            std::vector<uint64_t> userFrames;
            for (uint16_t off = 16; off + 8 <= len && userFrames.size() < 32; off += 8) {
                uint64_t ip = 0;
                std::memcpy(&ip, data + off, 8);
                // Keep user-mode frames only (< 0x0000800000000000)
                if (ip > 0x10000ULL && ip < 0x0000800000000000ULL) {
                    userFrames.push_back(ip);
                }
            }
            commitAllocLocked(pa.addr, pa.size, pa.kind, userFrames);
            return;
        }

        // 3. User-mode NT Heap ETW Provider (with ExtendedData StackTrace64)
        if (IsEqualGUID(g, kHeapTraceGuid)) {
            if (ev->EventHeader.ProcessId != m_targetPid || !data || len < 16) return;
            // Extract stack frames from ExtendedData if present
            std::vector<uint64_t> frames;
            for (USHORT i = 0; i < ev->ExtendedDataCount; ++i) {
                const auto &ext = ev->ExtendedData[i];
                if (ext.ExtType == EVENT_HEADER_EXT_TYPE_STACK_TRACE64 && ext.DataSize >= sizeof(EVENT_EXTENDED_ITEM_STACK_TRACE64)) {
                    const auto *st = reinterpret_cast<const EVENT_EXTENDED_ITEM_STACK_TRACE64 *>(ext.DataPtr);
                    const size_t nFrames = (ext.DataSize - offsetof(EVENT_EXTENDED_ITEM_STACK_TRACE64, Address)) / sizeof(ULONG64);
                    for (size_t k = 0; k < nFrames && frames.size() < 32; ++k) {
                        if (st->Address[k] > 0x10000ULL && st->Address[k] < 0x0000800000000000ULL) {
                            frames.push_back(st->Address[k]);
                        }
                    }
                }
            }
            // HeapAlloc (opcode 33) / HeapReAlloc (35) / HeapFree (36)
            if (op == 33 && len >= 32) {
                uint64_t reqSz = 0, addr = 0;
                std::memcpy(&reqSz, data + 8, 8);
                std::memcpy(&addr, data + 24, 8);
                m_allocEvents.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lk(m_mutex);
                commitAllocLocked(addr, reqSz, "Heap", frames);
            } else if (op == 35 && len >= 40) {
                uint64_t newAddr = 0, oldAddr = 0, reqSz = 0;
                std::memcpy(&newAddr, data + 8, 8);
                std::memcpy(&oldAddr, data + 16, 8);
                std::memcpy(&reqSz, data + 24, 8);
                m_freeEvents.fetch_add(1, std::memory_order_relaxed);
                m_allocEvents.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lk(m_mutex);
                if (oldAddr) commitFreeLocked(oldAddr);
                if (newAddr && reqSz > 0) commitAllocLocked(newAddr, reqSz, "Heap", frames);
            } else if (op == 36 && len >= 16) {
                uint64_t addr = 0;
                std::memcpy(&addr, data + 8, 8);
                m_freeEvents.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lk(m_mutex);
                commitFreeLocked(addr);
            }
        }
    }

    DWORD m_targetPid = 0;
    int64_t m_qpcFreq = 10000000LL;
    std::atomic<bool> m_running{false};
    std::wstring m_vaSessionName;
    std::wstring m_heapSessionName;
    TRACEHANDLE m_vaSessionHandle = 0;
    TRACEHANDLE m_heapSessionHandle = 0;
    std::atomic<TRACEHANDLE> m_vaTraceHandle{INVALID_PROCESSTRACE_HANDLE};
    std::atomic<TRACEHANDLE> m_heapTraceHandle{INVALID_PROCESSTRACE_HANDLE};
    std::thread m_vaThread;
    std::thread m_heapThread;

    std::atomic<uint64_t> m_allocEvents{0};
    std::atomic<uint64_t> m_freeEvents{0};
    std::atomic<uint64_t> m_lostEvents{0};

    std::mutex m_mutex;
    std::map<uint64_t, LiveEntry> m_liveAllocs;
    std::unordered_map<std::string, uint32_t> m_stackIds;
    std::vector<EtwStackAgg> m_stacks;
    std::unordered_map<uint32_t, PendingAlloc> m_pendingByTid;
};

// ===== Optional Dev Hook Controller (Injects RrsMemHook64.dll & talks over Overlapped Named Pipe) =====
class DevHookController
{
public:
    // Hard-timeout Overlapped Named Pipe RPC: never deadlocks RrsMemAgent when target is paused at a VS breakpoint!
    bool sendCommand(DWORD pid, const std::string &cmd, std::string *outResp, DWORD timeoutMs = 1800)
    {
        wchar_t pipeName[128];
        std::swprintf(pipeName, std::size(pipeName), L"\\\\.\\pipe\\RrsMemHook_%lu", pid);
        if (!WaitNamedPipeW(pipeName, (std::min<DWORD>)(timeoutMs, 800))) return false;
        HANDLE h = CreateFileW(pipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        HANDLE hEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hEv) {
            CloseHandle(h);
            return false;
        }

        const uint64_t deadline = GetTickCount64() + timeoutMs;
        auto runOv = [&](bool isWrite, void *buf, DWORD len, DWORD *outDone) -> bool {
            if (outDone) *outDone = 0;
            const uint64_t now = GetTickCount64();
            if (now >= deadline) return false;
            const DWORD rem = static_cast<DWORD>(deadline - now);
            ResetEvent(hEv);
            OVERLAPPED ov{};
            ov.hEvent = hEv;
            DWORD got = 0;
            const BOOL immediate = isWrite
                ? WriteFile(h, buf, len, &got, &ov)
                : ReadFile(h, buf, len, &got, &ov);
            if (immediate) {
                if (outDone) *outDone = got;
                return true;
            }
            if (GetLastError() != ERROR_IO_PENDING) return false;
            if (WaitForSingleObject(hEv, rem) != WAIT_OBJECT_0) {
                CancelIoEx(h, &ov);
                GetOverlappedResult(h, &ov, &got, TRUE); // Drain OVERLAPPED before stack unwind
                return false;
            }
            if (!GetOverlappedResult(h, &ov, &got, FALSE)) return false;
            if (outDone) *outDone = got;
            return true;
        };

        std::string payload = cmd + "\n";
        DWORD written = 0;
        const bool writeOk = runOv(true, payload.data(), static_cast<DWORD>(payload.size()), &written)
                             && written == payload.size();
        std::string resp;
        bool timedOut = !writeOk;
        bool gotCompleteLine = false;
        if (writeOk) {
            std::vector<char> buf(65536);
            while (true) {
                DWORD got = 0;
                if (!runOv(false, buf.data(), static_cast<DWORD>(buf.size()), &got)) {
                    if (resp.empty()) timedOut = true;
                    break;
                }
                if (got == 0) break;
                resp.append(buf.data(), got);
                if (!resp.empty() && resp.back() == '\n') {
                    gotCompleteLine = true;
                    break;
                }
                if (resp.size() > 16 * 1024 * 1024) break;
            }
        }
        CloseHandle(hEv);
        CloseHandle(h);
        if (timedOut) return false;
        if (outResp) {
            if (!gotCompleteLine || resp.empty()) return false;
            *outResp = std::move(resp);
        }
        return writeOk && (!outResp || !outResp->empty());
    }

    bool attach(DWORD pid, const std::wstring &dllPath, uint64_t sampleBytes, std::string *errOut)
    {
        // Already loaded in target process (including re-attaching after Quiescent Detach)?
        // Always send ATTACH <sampleBytes> unconditionally so sampleBytes==0 (Full 0-Loss) is applied too!
        std::string pingResp;
        if (sendCommand(pid, "PING", &pingResp, 1200)) {
            if (sendCommand(pid, "ATTACH " + std::to_string(sampleBytes), nullptr, 2000)) {
                m_attachedPid = pid;
                return true;
            }
        }

        if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            if (errOut) *errOut = "RrsMemHook64.dll not found next to RrsMemAgent.exe";
            return false;
        }

        HANDLE hProc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION
                                   | PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
        if (!hProc) {
            if (errOut) *errOut = "OpenProcess for Hook failed (Win32=" + std::to_string(GetLastError()) + ")";
            return false;
        }

        // Verify target is x64
        if (queryProcessArch(hProc) != "x64") {
            CloseHandle(hProc);
            if (errOut) *errOut = "Hook mode supports 64-bit (x64) processes only";
            return false;
        }

        const size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
        void *remoteBuf = VirtualAllocEx(hProc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!remoteBuf) {
            CloseHandle(hProc);
            if (errOut) *errOut = "VirtualAllocEx failed (Win32=" + std::to_string(GetLastError()) + ")";
            return false;
        }
        SIZE_T written = 0;
        if (!WriteProcessMemory(hProc, remoteBuf, dllPath.c_str(), bytes, &written)) {
            VirtualFreeEx(hProc, remoteBuf, 0, MEM_RELEASE);
            CloseHandle(hProc);
            if (errOut) *errOut = "WriteProcessMemory failed (Win32=" + std::to_string(GetLastError()) + ")";
            return false;
        }

        auto loadLibAddr = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
        HANDLE hThread = CreateRemoteThread(hProc, nullptr, 0, loadLibAddr, remoteBuf, 0, nullptr);
        if (!hThread) {
            VirtualFreeEx(hProc, remoteBuf, 0, MEM_RELEASE);
            CloseHandle(hProc);
            if (errOut) *errOut = "CreateRemoteThread(LoadLibraryW) failed (Win32=" + std::to_string(GetLastError()) + ")";
            return false;
        }
        const DWORD waitRc = WaitForSingleObject(hThread, 8000);
        DWORD remoteExitCode = 0;
        if (waitRc == WAIT_OBJECT_0) {
            GetExitCodeThread(hThread, &remoteExitCode);
            // Safe to release remote path buffer ONLY after LoadLibraryW thread has definitely exited!
            VirtualFreeEx(hProc, remoteBuf, 0, MEM_RELEASE);
        }
        CloseHandle(hThread);
        CloseHandle(hProc);

        if (waitRc != WAIT_OBJECT_0) {
            if (errOut) *errOut = "LoadLibraryW timed out in target process (possibly paused in debugger or Loader Lock)";
            return false;
        }

        // Wait up to 3s for pipe server inside RrsMemHook64.dll to come up
        for (int i = 0; i < 30; ++i) {
            if (sendCommand(pid, "PING", &pingResp, 1000)) {
                sendCommand(pid, "ATTACH " + std::to_string(sampleBytes), nullptr, 2000);
                m_attachedPid = pid;
                return true;
            }
            Sleep(100);
        }
        if (errOut) {
            *errOut = (remoteExitCode == 0)
                ? "LoadLibraryW returned NULL in target process (possibly blocked by AV/EDR or path inaccessible)"
                : "RrsMemHook64.dll loaded but pipe server did not respond (possibly blocked by AV/EDR)";
        }
        return false;
    }

    void detach()
    {
        if (m_attachedPid != 0) {
            sendCommand(m_attachedPid, "DETACH", nullptr);
            m_attachedPid = 0;
        }
    }

    DWORD attachedPid() const { return m_attachedPid; }

private:
    DWORD m_attachedPid = 0;
};

static std::string queryHostOsDisplay()
{
    HKEY hk = nullptr;
    std::string prod = "Windows";
    std::string disp;
    std::string build;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ | KEY_WOW64_64KEY, &hk) == ERROR_SUCCESS) {
        auto readStr = [&](const wchar_t *name) -> std::string {
            wchar_t buf[256]{};
            DWORD sz = sizeof(buf);
            DWORD type = 0;
            if (RegQueryValueExW(hk, name, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS && type == REG_SZ) {
                return wideToUtf8(buf);
            }
            return {};
        };
        const std::string p = readStr(L"ProductName");
        if (!p.empty()) prod = p;
        disp = readStr(L"DisplayVersion");
        build = readStr(L"CurrentBuildNumber");
        RegCloseKey(hk);
    }
    std::string out = prod;
    if (!disp.empty()) { out += " "; out += disp; }
    if (!build.empty()) { out += " (Build "; out += build; out += ")"; }
    return out;
}

static std::string queryHostSystemInfo(double *outRamGB, uint32_t *outCpuCores)
{
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    double ramGB = 0.0;
    if (GlobalMemoryStatusEx(&ms)) {
        ramGB = static_cast<double>(ms.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0);
    }
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    if (outRamGB) *outRamGB = ramGB;
    if (outCpuCores) *outCpuCores = si.dwNumberOfProcessors;
    return queryHostOsDisplay();
}

// ===== Mode 2: Unified Monitoring Loop =====
int runMonitorLoop(const std::wstring &workDir)
{
    CreateDirectoryW(workDir.c_str(), nullptr);
    const std::wstring cmdDir = workDir + L"\\commands";
    const std::wstring doneDir = cmdDir + L"\\done";
    CreateDirectoryW(cmdDir.c_str(), nullptr);
    CreateDirectoryW(doneDir.c_str(), nullptr);

    const std::wstring cfgPath = workDir + L"\\config.json";
    std::string cfgText;
    for (int i = 0; i < 60 && cfgText.empty(); ++i) {
        cfgText = readFileStripBom(cfgPath);
        if (cfgText.empty()) Sleep(250);
    }
    if (cfgText.empty()) return 2;

    const std::string targetName = jsonGetString(cfgText, "target_name");
    std::string targetPath = jsonGetString(cfgText, "target_path");
    DWORD curPid = static_cast<DWORD>(jsonGetInt64(cfgText, "initial_pid", 0));
    int64_t curStartTicks = jsonGetInt64(cfgText, "initial_start_ticks", 0);
    const int intervalSec = (std::max)(1, static_cast<int>(jsonGetInt64(cfgText, "sample_interval_sec", 5)));
    const int durationHours = static_cast<int>(jsonGetInt64(cfgText, "duration_hours", 24));
    const int layer1IntervalSec = (std::max)(15, static_cast<int>(jsonGetInt64(cfgText, "layer1_interval_sec", 60)));
    const std::string initialEngine = jsonGetString(cfgText, "stack_engine", "none"); // "none", "etw", "hook"
    uint64_t hookSampleBytes = static_cast<uint64_t>((std::max<int64_t>)(0, jsonGetInt64(cfgText, "hook_sample_bytes", 0)));

    // Find RrsMemHook64.dll next to RrsMemAgent.exe
    wchar_t selfPathBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, selfPathBuf, static_cast<DWORD>(std::size(selfPathBuf)));
    std::wstring selfDir(selfPathBuf);
    size_t slash = selfDir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) selfDir.resize(slash);
    const std::wstring hookDllPath = selfDir + L"\\RrsMemHook64.dll";

    const std::wstring csvPath = workDir + L"\\samples.csv";
    const std::wstring layer1Path = workDir + L"\\layer1.jsonl";
    const std::wstring statusPath = workDir + L"\\status.json";
    const std::wstring liveStacksPath = workDir + L"\\live_stacks.json";

    if (GetFileAttributesW(csvPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        writeFileAtomicUtf8(csvPath, "idx,ts,elapsed_s,pid,process_key,priv_mb,ws_mb,handles,threads,gdi,user,cpu_pct,gpu_ded_mb,gpu_shr_mb,gap,batch\r\n");
    }

    GpuSampler gpu;
    LiveEtwTracer etw;
    DevHookController hook;
    std::string activeStackEngine = "none";
    std::string lastEngineMsg;
    double hostRamGB = 0.0;
    uint32_t hostCpuCores = 0;
    const std::string hostOs = queryHostSystemInfo(&hostRamGB, &hostCpuCores);

    auto writeStatus = [&](const std::string &state, const std::string &detail, double elapsedSec,
                           bool stopped = false, const std::string &stopReason = {}) {
        std::string js;
        js.reserve(640);
        js += "{\"state\":\""; js += jsonEscape(state);
        js += "\",\"detail\":\""; js += jsonEscape(detail);
        js += "\",\"process_name\":\""; js += jsonEscape(targetName);
        js += "\",\"pid\":"; js += std::to_string(curPid);
        js += ",\"start_ticks\":"; js += std::to_string(curStartTicks);
        js += ",\"image_path\":\""; js += jsonEscape(targetPath);
        char ebuf[128];
        std::snprintf(ebuf, sizeof(ebuf), "\",\"elapsed_sec\":%.1f,\"host_ram_gb\":%.1f,\"host_cpu_cores\":%u",
                      elapsedSec, hostRamGB, static_cast<unsigned>(hostCpuCores));
        js += ebuf;
        js += ",\"host_os\":\""; js += jsonEscape(hostOs);
        js += "\",\"stack_engine\":\""; js += jsonEscape(activeStackEngine);
        js += "\",\"stack_engine_msg\":\""; js += jsonEscape(lastEngineMsg);
        js += "\",\"stopped\":"; js += (stopped ? "true" : "false");
        js += ",\"stop_reason\":\""; js += jsonEscape(stopReason);
        js += "\",\"time\":\""; js += formatUtcIsoNow();
        js += "\"}";
        writeFileAtomicUtf8(statusPath, js);
    };

    auto startStackEngine = [&](const std::string &want, uint64_t sampleBytes) {
        if (curPid == 0) {
            lastEngineMsg = "等待目标进程就绪后再启动堆栈追踪";
            return;
        }
        etw.stop();
        hook.detach();
        activeStackEngine = "none";
        if (want == "etw") {
            std::string err;
            if (etw.start(curPid, &err)) {
                activeStackEngine = "ETW";
                lastEngineMsg = "零侵入实时 ETW（VirtualAlloc + Heap）运行中";
            } else {
                lastEngineMsg = "ETW 启动失败：" + err;
            }
        } else if (want == "hook") {
            std::string err;
            if (hook.attach(curPid, hookDllPath, sampleBytes, &err)) {
                activeStackEngine = "Hook";
                lastEngineMsg = (sampleBytes == 0)
                    ? "精准全量 Hook（0 丢包）运行中"
                    : ("精准定位 Hook（泊松无偏采样 " + std::to_string(sampleBytes / 1024) + " KB）运行中");
            } else {
                lastEngineMsg = "精准 Hook 未能加载（" + err + "），已自动降级为零侵入只读趋势与 Layer 1 监控";
            }
        }
    };

    const uint64_t startTickMs = GetTickCount64();
    uint64_t lastSampleTickMs = 0;
    uint64_t lastLayer1TickMs = 0;
    uint64_t lastStackFlushTickMs = 0;
    double lastCpuSec = -1.0;
    double lastElapsedSec = -1.0;
    int idx = 0;
    int batch = 0;
    std::string desiredEngine = initialEngine;
    bool engineStartedForCurrentPid = false;
    std::string stopReason;

    while (true) {
        const uint64_t nowMs = GetTickCount64();
        const double elapsedSec = static_cast<double>(nowMs - startTickMs) / 1000.0;
        if (durationHours > 0 && elapsedSec >= static_cast<double>(durationHours) * 3600.0) {
            stopReason = "达到预设时长";
            break;
        }

        // 1. Poll command directory every 300ms for instant responsiveness
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((cmdDir + L"\\*.json").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            std::vector<std::wstring> cmdFiles;
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) cmdFiles.push_back(fd.cFileName);
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
            std::sort(cmdFiles.begin(), cmdFiles.end());

            for (const auto &fn : cmdFiles) {
                const std::wstring full = cmdDir + L"\\" + fn;
                const std::string body = readFileStripBom(full);
                MoveFileExW(full.c_str(), (doneDir + L"\\" + fn).c_str(), MOVEFILE_REPLACE_EXISTING);
                const std::string cmd = jsonGetString(body, "command");
                if (cmd == "stop_run") {
                    stopReason = jsonGetString(body, "reason", "用户请求停止");
                    break;
                } else if (cmd == "start_etw") {
                    desiredEngine = "etw";
                    engineStartedForCurrentPid = true;
                    startStackEngine("etw", 0);
                } else if (cmd == "stop_etw" || cmd == "stop_stack") {
                    desiredEngine = "none";
                    etw.stop();
                    hook.detach();
                    activeStackEngine = "none";
                    lastEngineMsg = "已停止实时堆栈追踪";
                } else if (cmd == "start_hook") {
                    desiredEngine = "hook";
                    hookSampleBytes = static_cast<uint64_t>((std::max<int64_t>)(0, jsonGetInt64(body, "sample_bytes", 0)));
                    engineStartedForCurrentPid = true;
                    startStackEngine("hook", hookSampleBytes);
                } else if (cmd == "stop_hook") {
                    desiredEngine = "none";
                    hook.detach();
                    if (activeStackEngine == "Hook") activeStackEngine = "none";
                    lastEngineMsg = "已安全卸载 Hook";
                } else if (cmd == "set_baseline") {
                    if (activeStackEngine == "ETW") {
                        HANDLE hP = curPid ? OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, curPid) : nullptr;
                        etw.setBaseline(hP);
                        if (hP) CloseHandle(hP);
                    } else if (activeStackEngine == "Hook" && curPid != 0) {
                        hook.sendCommand(curPid, "BASELINE", nullptr);
                    }
                    lastEngineMsg = "已更新 pprof 对比基准（" + formatLocalNow() + "）";
                } else if (cmd == "capture_layer1" && curPid != 0) {
                    appendFileUtf8(layer1Path, captureLayer1Json(curPid) + "\r\n");
                    lastLayer1TickMs = nowMs;
                }
            }
        }
        if (!stopReason.empty()) break;

        // 2. Verify or locate target process
        bool alive = false;
        if (curPid != 0) {
            int64_t ticks = 0;
            std::string img;
            if (queryProcessBasic(curPid, &img, &ticks, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
                if (curStartTicks == 0 || ticks == curStartTicks) {
                    alive = true;
                    if (curStartTicks == 0) curStartTicks = ticks;
                    if (targetPath.empty() && !img.empty()) targetPath = img;
                }
            }
            if (!alive) {
                etw.stop();
                hook.detach();
                activeStackEngine = "none";
                engineStartedForCurrentPid = false; // Re-attach configured engine automatically when target restarts!
                curPid = 0;
                curStartTicks = 0;
                lastCpuSec = -1.0;
            }
        }
        if (!alive && !targetName.empty()) {
            const std::string wantLower = toLowerAscii(targetName);
            std::string wantPathLower = toLowerAscii(targetPath);
            std::replace(wantPathLower.begin(), wantPathLower.end(), '/', '\\');
            HANDLE pSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (pSnap != INVALID_HANDLE_VALUE) {
                std::vector<DWORD> nameHits;
                std::vector<DWORD> pathHits;
                PROCESSENTRY32W pe{};
                pe.dwSize = sizeof(pe);
                if (Process32FirstW(pSnap, &pe)) {
                    do {
                        if (toLowerAscii(wideToUtf8(pe.szExeFile)) == wantLower) {
                            nameHits.push_back(pe.th32ProcessID);
                            if (!wantPathLower.empty()) {
                                std::string candImg;
                                if (queryProcessBasic(pe.th32ProcessID, &candImg, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
                                    std::string lowImg = toLowerAscii(candImg);
                                    std::replace(lowImg.begin(), lowImg.end(), '/', '\\');
                                    if (lowImg == wantPathLower) pathHits.push_back(pe.th32ProcessID);
                                }
                            }
                        }
                    } while (Process32NextW(pSnap, &pe));
                }
                CloseHandle(pSnap);
                const DWORD matchedPid = (pathHits.size() == 1) ? pathHits[0]
                    : (nameHits.size() == 1 ? nameHits[0] : 0);
                if (matchedPid != 0) {
                    curPid = matchedPid;
                    queryProcessBasic(curPid, &targetPath, &curStartTicks, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
                    alive = true;
                    engineStartedForCurrentPid = false;
                    lastLayer1TickMs = 0;
                }
            }
        }

        if (!alive) {
            if (lastSampleTickMs == 0 || nowMs - lastSampleTickMs >= static_cast<uint64_t>(intervalSec) * 1000ULL) {
                writeStatus("WaitingForTarget", "等待目标进程启动或重连…", elapsedSec);
                lastSampleTickMs = nowMs;
            }
            Sleep(300);
            continue;
        }

        // Start requested stack engine whenever process becomes alive (including after target restart)
        if (!engineStartedForCurrentPid) {
            engineStartedForCurrentPid = true;
            if (desiredEngine == "etw" || desiredEngine == "hook") {
                startStackEngine(desiredEngine, hookSampleBytes);
            }
        }

        // 3. Layer 0 periodic sample
        if (lastSampleTickMs == 0 || nowMs - lastSampleTickMs >= static_cast<uint64_t>(intervalSec) * 1000ULL) {
            double privMB = 0.0, wsMB = 0.0, cpuTot = -1.0;
            int handles = -1, gdi = -1, user = -1;
            if (queryProcessBasic(curPid, nullptr, nullptr, nullptr, &privMB, &wsMB, &handles, &gdi, &user, &cpuTot)) {
                const int threads = countProcessThreads(curPid);
                double cpuPct = -1.0;
                if (lastCpuSec >= 0.0 && cpuTot >= lastCpuSec && elapsedSec > lastElapsedSec) {
                    cpuPct = (cpuTot - lastCpuSec) / (elapsedSec - lastElapsedSec) * 100.0;
                }
                lastCpuSec = cpuTot;
                double gpuDed = -1.0, gpuShr = -1.0;
                gpu.sampleForPid(curPid, &gpuDed, &gpuShr);
                const int gap = (lastElapsedSec >= 0.0 && (elapsedSec - lastElapsedSec) > (std::max)(intervalSec * 3.0, 60.0)) ? 1 : 0;
                ++idx; ++batch;
                const std::string pkey = std::to_string(curPid) + "_" + std::to_string(curStartTicks);

                auto optInt = [](int v) { return v < 0 ? std::string() : std::to_string(v); };
                auto optDbl = [](double v, int prec) {
                    if (v < 0.0) return std::string();
                    char b[32];
                    std::snprintf(b, sizeof(b), prec == 1 ? "%.1f" : "%.2f", v);
                    return std::string(b);
                };

                char lineBuf[512];
                std::snprintf(lineBuf, sizeof(lineBuf), "%d,%s,%.1f,%lu,%s,%.2f,%.2f,%s,%s,%s,%s,%s,%s,%s,%d,%d\r\n",
                              idx, formatLocalNow().c_str(), elapsedSec, curPid, pkey.c_str(), privMB, wsMB,
                              optInt(handles).c_str(), optInt(threads).c_str(), optInt(gdi).c_str(), optInt(user).c_str(),
                              optDbl(cpuPct, 1).c_str(), optDbl(gpuDed, 2).c_str(), optDbl(gpuShr, 2).c_str(), gap, batch);
                appendFileUtf8(csvPath, lineBuf);
                lastElapsedSec = elapsedSec;
                lastSampleTickMs = nowMs;

                char dBuf[160];
                std::snprintf(dBuf, sizeof(dBuf), "采集中（PID %lu · Private %.1f MB · 引擎 %s）",
                              curPid, privMB, activeStackEngine.c_str());
                writeStatus("Running", dBuf, elapsedSec);
            }
        }

        // 4. Layer 1 periodic capture (immediately at start + every layer1IntervalSec)
        if (lastLayer1TickMs == 0 || nowMs - lastLayer1TickMs >= static_cast<uint64_t>(layer1IntervalSec) * 1000ULL) {
            appendFileUtf8(layer1Path, captureLayer1Json(curPid) + "\r\n");
            lastLayer1TickMs = nowMs;
        }

        // 5. Flush live stack snapshot every 3 seconds when ETW or Hook is active
        if (activeStackEngine != "none" && (lastStackFlushTickMs == 0 || nowMs - lastStackFlushTickMs >= 3000ULL)) {
            if (activeStackEngine == "ETW" && etw.isRunning()) {
                HANDLE hP = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, curPid);
                const std::string snapJson = etw.buildSnapshotJson(hP);
                if (hP) CloseHandle(hP);
                writeFileAtomicUtf8(liveStacksPath, snapJson);
            } else if (activeStackEngine == "Hook") {
                std::string snapJson;
                if (hook.sendCommand(curPid, "SNAPSHOT", &snapJson, 1800)) {
                    writeFileAtomicUtf8(liveStacksPath, snapJson);
                    if (lastEngineMsg.find("暂缓刷新") != std::string::npos) {
                        lastEngineMsg = (hookSampleBytes == 0)
                            ? "精准全量 Hook（0 丢包）运行中"
                            : ("精准定位 Hook（泊松无偏采样 " + std::to_string(hookSampleBytes / 1024) + " KB）运行中");
                    }
                } else {
                    lastEngineMsg = "Hook 管道响应超时（目标进程可能处于断点挂起态），曲线采样继续，堆栈暂缓刷新";
                }
            }
            lastStackFlushTickMs = nowMs;
        }

        Sleep(300);
    }

    // Final Layer 1 & live stacks flush before clean teardown
    if (curPid != 0) {
        appendFileUtf8(layer1Path, captureLayer1Json(curPid) + "\r\n");
        if (activeStackEngine == "ETW" && etw.isRunning()) {
            HANDLE hP = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, curPid);
            writeFileAtomicUtf8(liveStacksPath, etw.buildSnapshotJson(hP));
            if (hP) CloseHandle(hP);
        } else if (activeStackEngine == "Hook") {
            std::string snapJson;
            if (hook.sendCommand(curPid, "SNAPSHOT", &snapJson)) {
                writeFileAtomicUtf8(liveStacksPath, snapJson);
            }
        }
    }

    etw.stop();
    hook.detach();
    writeStatus("Stopped", "采集已结束：" + stopReason,
                static_cast<double>(GetTickCount64() - startTickMs) / 1000.0, true, stopReason);
    return 0;
}

} // namespace

int wmain(int argc, wchar_t *argv[])
{
    // Enable SeDebugPrivilege when running elevated so we can inspect/attach to Session 1 / protected processes
    HANDLE hTok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hTok)) {
        LUID luid{};
        if (LookupPrivilegeValueW(nullptr, L"SeDebugPrivilege", &luid)) {
            TOKEN_PRIVILEGES tp{};
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Luid = luid;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(hTok, FALSE, &tp, sizeof(tp), nullptr, nullptr);
        }
        CloseHandle(hTok);
    }

    std::wstring mode;
    std::wstring workDir;
    std::wstring highlightDir;
    std::wstring outPath;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg(argv[i]);
        if (arg == L"--enum-processes") mode = L"enum";
        else if (arg == L"--run") mode = L"run";
        else if (arg == L"--workdir" && i + 1 < argc) workDir = argv[++i];
        else if (arg == L"--highlight-dir" && i + 1 < argc) highlightDir = argv[++i];
        else if (arg == L"--out" && i + 1 < argc) outPath = argv[++i];
    }

    if (mode == L"enum") return runEnumProcesses(highlightDir, outPath);
    if (mode == L"run" && !workDir.empty()) return runMonitorLoop(workDir);
    std::fprintf(stderr, "Usage:\n  RrsMemAgent --enum-processes [--highlight-dir <dir>] [--out <file>]\n  RrsMemAgent --run --workdir <dir>\n");
    return 2;
}
