#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace RrsAgent {

inline std::string wideToUtf8(const wchar_t *w, int wlen = -1)
{
    if (!w || wlen == 0) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w, wlen, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, wlen, out.data(), needed, nullptr, nullptr);
    if (wlen < 0 && !out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

inline std::string wideToUtf8(const std::wstring &ws)
{
    if (ws.empty()) return {};
    return wideToUtf8(ws.c_str(), static_cast<int>(ws.size()));
}

inline std::wstring utf8ToWide(const std::string &s)
{
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

inline std::string jsonEscape(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '\"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

inline std::string toLowerAscii(std::string s)
{
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

inline std::wstring toLowerWideAscii(std::wstring s)
{
    for (wchar_t &c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s;
}

inline std::string leafNameUtf8(const std::string &path)
{
    size_t pos = path.find_last_of("\\/");
    return (pos == std::string::npos) ? path : path.substr(pos + 1);
}

inline std::string formatLocalNow()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

inline std::string formatUtcIsoNow()
{
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

inline bool writeFileAtomicUtf8(const std::wstring &targetPath, const std::string &utf8)
{
    const std::wstring tmpPath = targetPath + L".partial";
    HANDLE h = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = utf8.empty() ? TRUE
        : WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(h);
    if (!ok || written != utf8.size()) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (MoveFileExW(tmpPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
            return true;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION) {
            break;
        }
        Sleep(15);
    }
    DeleteFileW(tmpPath.c_str());
    return false;
}

inline bool appendFileUtf8(const std::wstring &targetPath, const std::string &utf8)
{
    HANDLE h = CreateFileW(targetPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(h);
    return ok && written == utf8.size();
}

inline std::string readFileStripBom(const std::wstring &path)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 64 * 1024 * 1024) {
        CloseHandle(h);
        return {};
    }
    std::string data(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD readBytes = 0;
    BOOL ok = ReadFile(h, data.data(), static_cast<DWORD>(sz.QuadPart), &readBytes, nullptr);
    CloseHandle(h);
    if (!ok) return {};
    data.resize(readBytes);
    if (data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xEF
        && static_cast<unsigned char>(data[1]) == 0xBB && static_cast<unsigned char>(data[2]) == 0xBF) {
        data.erase(0, 3);
    }
    return data;
}

struct ModuleInfo
{
    std::string name;
    std::string fullPath;
    uint64_t baseAddress = 0;
    uint64_t size = 0;
    std::string pdbName;
    std::string guidAge;
    std::string fileVersion;
    std::string peTimestamp;
    std::string fileMtime;
    uint64_t fileSize = 0;
};

inline std::string formatLocalFileTime(const FILETIME &utcFt)
{
    FILETIME localFt{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&utcFt, &localFt) || !FileTimeToSystemTime(&localFt, &st)) {
        return {};
    }
    if (st.wYear < 1990 || st.wYear > 2100) return {};
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

inline std::string formatPeUnixTimeLocal(uint32_t unixSec)
{
    // 排除 0 及 /BREPRO 确定性构建哈希（只接受 2000-01-01 ~ 当前 UTC + 1 天 的合法时间戳）
    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    const uint64_t nowTicks = (static_cast<uint64_t>(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
    const uint64_t nowUnix = (nowTicks / 10000000ULL > 11644473600ULL)
        ? (nowTicks / 10000000ULL - 11644473600ULL)
        : 0ULL;
    const uint64_t maxUnix = (nowUnix > 946684800ULL) ? (nowUnix + 86400ULL) : 4102444800ULL;
    if (unixSec < 946684800u || static_cast<uint64_t>(unixSec) > maxUnix) return {};
    const uint64_t ticks = (static_cast<uint64_t>(unixSec) + 11644473600ULL) * 10000000ULL;
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    return formatLocalFileTime(ft);
}

inline std::string readPeFileVersionString(const std::wstring &pePath)
{
    using FnGetSizeW = DWORD (WINAPI *)(LPCWSTR, LPDWORD);
    using FnGetInfoW = BOOL (WINAPI *)(LPCWSTR, DWORD, DWORD, LPVOID);
    using FnVerQueryW = BOOL (WINAPI *)(LPCVOID, LPCWSTR, LPVOID *, PUINT);

    static HMODULE s_hVer = LoadLibraryW(L"version.dll");
    static auto s_pGetSize = s_hVer ? reinterpret_cast<FnGetSizeW>(GetProcAddress(s_hVer, "GetFileVersionInfoSizeW")) : nullptr;
    static auto s_pGetInfo = s_hVer ? reinterpret_cast<FnGetInfoW>(GetProcAddress(s_hVer, "GetFileVersionInfoW")) : nullptr;
    static auto s_pQuery = s_hVer ? reinterpret_cast<FnVerQueryW>(GetProcAddress(s_hVer, "VerQueryValueW")) : nullptr;
    if (!s_pGetSize || !s_pGetInfo || !s_pQuery) return {};

    DWORD dummy = 0;
    const DWORD sz = s_pGetSize(pePath.c_str(), &dummy);
    if (sz == 0 || sz > 2 * 1024 * 1024) return {};
    std::vector<uint8_t> buf(sz);
    if (!s_pGetInfo(pePath.c_str(), 0, sz, buf.data())) return {};
    VS_FIXEDFILEINFO *ffi = nullptr;
    UINT ffiLen = 0;
    if (!s_pQuery(buf.data(), L"\\", reinterpret_cast<LPVOID *>(&ffi), &ffiLen) || !ffi || ffiLen < sizeof(VS_FIXEDFILEINFO)) {
        return {};
    }
    const uint32_t ms = ffi->dwFileVersionMS;
    const uint32_t ls = ffi->dwFileVersionLS;
    if (ms == 0 && ls == 0) return {};
    char ver[64];
    std::snprintf(ver, sizeof(ver), "%u.%u.%u.%u",
                  static_cast<unsigned>((ms >> 16) & 0xFFFFu),
                  static_cast<unsigned>(ms & 0xFFFFu),
                  static_cast<unsigned>((ls >> 16) & 0xFFFFu),
                  static_cast<unsigned>(ls & 0xFFFFu));
    return ver;
}

// 从磁盘 PE 文件读取 RSDS 调试信息（PDB 名称 + GUID+Age）以及 PE 编译时间、文件修改时间、文件大小
inline bool readPeRsdsIdentity(const std::wstring &pePath,
                               std::string *outPdbName,
                               std::string *outGuidAge,
                               std::string *outPeTimestamp = nullptr,
                               std::string *outFileMtime = nullptr,
                               uint64_t *outFileSize = nullptr)
{
    HANDLE h = CreateFileW(pePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fileSz{};
    if (!GetFileSizeEx(h, &fileSz) || fileSz.QuadPart < 64) {
        CloseHandle(h);
        return false;
    }
    if (outFileSize) *outFileSize = static_cast<uint64_t>(fileSz.QuadPart);
    if (outFileMtime) {
        FILETIME ftWrite{};
        if (GetFileTime(h, nullptr, nullptr, &ftWrite)) {
            *outFileMtime = formatLocalFileTime(ftWrite);
        }
    }
    HANDLE hMap = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!hMap) {
        CloseHandle(h);
        return false;
    }
    const auto *base = static_cast<const uint8_t *>(MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0));
    if (!base) {
        CloseHandle(hMap);
        CloseHandle(h);
        return false;
    }
    const uint64_t totalSz = static_cast<uint64_t>(fileSz.QuadPart);
    bool found = false;

    auto readU16 = [&](uint64_t off) -> uint16_t {
        uint16_t v = 0;
        std::memcpy(&v, base + off, 2);
        return v;
    };
    auto readU32 = [&](uint64_t off) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, base + off, 4);
        return v;
    };

    if (base[0] == 'M' && base[1] == 'Z') {
        const uint32_t peOff = readU32(0x3C);
        if (static_cast<uint64_t>(peOff) + 24 <= totalSz && readU32(peOff) == 0x00004550u) {
            if (outPeTimestamp) {
                *outPeTimestamp = formatPeUnixTimeLocal(readU32(peOff + 8));
            }
            const uint16_t numSec = readU16(peOff + 6);
            const uint16_t optSz = readU16(peOff + 20);
            const uint64_t optOff = static_cast<uint64_t>(peOff) + 24;
            if (optOff + optSz <= totalSz && optSz >= 120) {
                const uint16_t magic = readU16(optOff);
                const uint64_t dataDirOff = (magic == 0x20B) ? (optOff + 112) : (optOff + 96);
                const uint64_t dbgEntry = dataDirOff + 6 * 8;
                if (dbgEntry + 8 <= totalSz) {
                    const uint32_t dbgRva = readU32(dbgEntry);
                    const uint32_t dbgSz = readU32(dbgEntry + 4);
                    const uint64_t secOff = optOff + optSz;
                    auto rvaToOff = [&](uint32_t rva) -> int64_t {
                        for (uint16_t i = 0; i < numSec; ++i) {
                            const uint64_t s = secOff + static_cast<uint64_t>(i) * 40;
                            if (s + 40 > totalSz) break;
                            const uint32_t vSz = readU32(s + 8);
                            const uint32_t vAddr = readU32(s + 12);
                            const uint32_t rSz = readU32(s + 16);
                            const uint32_t rPtr = readU32(s + 20);
                            const uint32_t span = (std::max)(vSz, rSz);
                            if (rva >= vAddr && rva < vAddr + span) {
                                return static_cast<int64_t>(rPtr) + static_cast<int64_t>(rva - vAddr);
                            }
                        }
                        return -1;
                    };
                    const int64_t dbgOff = (dbgRva && dbgSz >= 28) ? rvaToOff(dbgRva) : -1;
                    if (dbgOff >= 0) {
                        const uint32_t cnt = dbgSz / 28;
                        for (uint32_t i = 0; i < cnt; ++i) {
                            const uint64_t e = static_cast<uint64_t>(dbgOff) + static_cast<uint64_t>(i) * 28;
                            if (e + 28 > totalSz) break;
                            const uint32_t type = readU32(e + 12);
                            const uint32_t szData = readU32(e + 16);
                            const uint32_t ptrRaw = readU32(e + 24);
                            if (type != 2u || szData < 24 || static_cast<uint64_t>(ptrRaw) + szData > totalSz) continue;
                            const uint8_t *cv = base + ptrRaw;
                            if (cv[0] == 'R' && cv[1] == 'S' && cv[2] == 'D' && cv[3] == 'S') {
                                uint32_t d1 = 0, age = 0;
                                uint16_t d2 = 0, d3 = 0;
                                std::memcpy(&d1, cv + 4, 4);
                                std::memcpy(&d2, cv + 8, 2);
                                std::memcpy(&d3, cv + 10, 2);
                                std::memcpy(&age, cv + 20, 4);
                                char gbuf[64];
                                std::snprintf(gbuf, sizeof(gbuf),
                                              "%08X%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X%X",
                                              d1, d2, d3, cv[12], cv[13], cv[14], cv[15],
                                              cv[16], cv[17], cv[18], cv[19], age);
                                size_t strLen = 0;
                                while (strLen < szData - 24 && cv[24 + strLen] != 0) ++strLen;
                                std::string pdbFull(reinterpret_cast<const char *>(cv + 24), strLen);
                                if (outPdbName) *outPdbName = leafNameUtf8(pdbFull);
                                if (outGuidAge) *outGuidAge = gbuf;
                                found = true;
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    UnmapViewOfFile(base);
    CloseHandle(hMap);
    CloseHandle(h);
    return found;
}

// 枚举目标进程所有模块及其 RSDS 符号标识
inline std::vector<ModuleInfo> enumerateProcessModules(HANDLE hProc, bool includeRsds = true)
{
    std::vector<ModuleInfo> out;
    std::vector<HMODULE> mods(512);
    DWORD needed = 0;
    if (!EnumProcessModulesEx(hProc, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed, LIST_MODULES_ALL)) {
        return out;
    }
    if (needed > mods.size() * sizeof(HMODULE)) {
        mods.resize(needed / sizeof(HMODULE) + 16);
        if (!EnumProcessModulesEx(hProc, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed, LIST_MODULES_ALL)) {
            return out;
        }
    }
    const size_t count = needed / sizeof(HMODULE);
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        MODULEINFO mi{};
        if (!GetModuleInformation(hProc, mods[i], &mi, sizeof(mi))) continue;
        wchar_t wpath[MAX_PATH * 4]{};
        DWORD len = GetModuleFileNameExW(hProc, mods[i], wpath, static_cast<DWORD>(std::size(wpath)));
        std::wstring wp(wpath, len);
        ModuleInfo info;
        info.fullPath = wideToUtf8(wp);
        info.name = leafNameUtf8(info.fullPath);
        info.baseAddress = reinterpret_cast<uint64_t>(mi.lpBaseOfDll);
        info.size = mi.SizeOfImage;
        if (includeRsds && !wp.empty()) {
            readPeRsdsIdentity(wp, &info.pdbName, &info.guidAge, &info.peTimestamp, &info.fileMtime, &info.fileSize);
            info.fileVersion = readPeFileVersionString(wp);
        }
        out.push_back(std::move(info));
    }
    std::sort(out.begin(), out.end(), [](const ModuleInfo &a, const ModuleInfo &b) {
        return a.baseAddress < b.baseAddress;
    });
    return out;
}

inline int findModuleForAddress(const std::vector<ModuleInfo> &sortedMods, uint64_t addr, uint64_t *outRva)
{
    if (sortedMods.empty() || addr == 0) return -1;
    auto it = std::upper_bound(sortedMods.begin(), sortedMods.end(), addr,
        [](uint64_t val, const ModuleInfo &m) { return val < m.baseAddress; });
    if (it == sortedMods.begin()) return -1;
    --it;
    if (addr >= it->baseAddress && addr < it->baseAddress + it->size) {
        if (outRva) *outRva = addr - it->baseAddress;
        return static_cast<int>(it - sortedMods.begin());
    }
    return -1;
}

inline void appendUtf8CodePoint(std::string &out, uint32_t cp)
{
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

inline bool parseHex4(const std::string &s, size_t pos, uint16_t *outVal)
{
    if (pos + 4 > s.size()) return false;
    uint16_t v = 0;
    for (size_t i = 0; i < 4; ++i) {
        const char c = s[pos + i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= static_cast<uint16_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v |= static_cast<uint16_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= static_cast<uint16_t>(c - 'A' + 10);
        else return false;
    }
    if (outVal) *outVal = v;
    return true;
}

// 词法感知的平面 JSON 键值定位（严格跳过字符串值内部内容，杜绝属性值包含同名键子串时误匹配）
inline size_t jsonFindKeyValuePos(const std::string &json, const std::string &key)
{
    bool expectingKey = false;
    size_t i = 0;
    const size_t n = json.size();
    while (i < n) {
        const char c = json[i];
        if (c == '{' || c == ',') {
            expectingKey = true;
            ++i;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++i;
            continue;
        }
        if (c == '\"') {
            const size_t strStart = ++i;
            std::string token;
            while (i < n && json[i] != '\"') {
                if (json[i] == '\\' && i + 1 < n) {
                    ++i;
                    token.push_back(json[i]);
                } else {
                    token.push_back(json[i]);
                }
                ++i;
            }
            if (i < n && json[i] == '\"') ++i;
            (void)strStart;
            if (expectingKey) {
                while (i < n && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) ++i;
                if (i < n && json[i] == ':') {
                    ++i;
                    while (i < n && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) ++i;
                    expectingKey = false;
                    if (token == key) return i;
                    continue;
                }
            }
            expectingKey = false;
            continue;
        }
        expectingKey = false;
        ++i;
    }
    return std::string::npos;
}

// 极简 JSON 字段提取（支持 \uXXXX 转义解码与 64 位整数字符串/数值双格式读取）
inline std::string jsonGetString(const std::string &json, const std::string &key, const std::string &defVal = {})
{
    size_t pos = jsonFindKeyValuePos(json, key);
    if (pos == std::string::npos || pos >= json.size() || json[pos] != '\"') return defVal;
    ++pos;
    std::string val;
    while (pos < json.size() && json[pos] != '\"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) {
            ++pos;
            switch (json[pos]) {
            case '\"': val.push_back('\"'); break;
            case '\\': val.push_back('\\'); break;
            case '/': val.push_back('/'); break;
            case 'b': val.push_back('\b'); break;
            case 'f': val.push_back('\f'); break;
            case 'n': val.push_back('\n'); break;
            case 'r': val.push_back('\r'); break;
            case 't': val.push_back('\t'); break;
            case 'u': {
                uint16_t u1 = 0;
                if (parseHex4(json, pos + 1, &u1)) {
                    pos += 4;
                    uint32_t cp = u1;
                    if (u1 >= 0xD800u && u1 <= 0xDBFFu && pos + 6 < json.size()
                        && json[pos + 1] == '\\' && json[pos + 2] == 'u') {
                        uint16_t u2 = 0;
                        if (parseHex4(json, pos + 3, &u2) && u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                            cp = 0x10000u + (((static_cast<uint32_t>(u1) - 0xD800u) << 10)
                                             | (static_cast<uint32_t>(u2) - 0xDC00u));
                            pos += 6;
                        }
                    }
                    appendUtf8CodePoint(val, cp);
                } else {
                    val.push_back('u');
                }
                break;
            }
            default: val.push_back(json[pos]); break;
            }
        } else {
            val.push_back(json[pos]);
        }
        ++pos;
    }
    return val;
}

inline int64_t jsonGetInt64(const std::string &json, const std::string &key, int64_t defVal = 0)
{
    size_t pos = jsonFindKeyValuePos(json, key);
    if (pos == std::string::npos || pos >= json.size()) return defVal;
    if (json[pos] == '\"') ++pos;
    char *endp = nullptr;
    long long v = std::strtoll(json.c_str() + pos, &endp, 10);
    return (endp != json.c_str() + pos) ? static_cast<int64_t>(v) : defVal;
}

inline bool jsonGetBool(const std::string &json, const std::string &key, bool defVal = false)
{
    size_t pos = jsonFindKeyValuePos(json, key);
    if (pos == std::string::npos || pos >= json.size()) return defVal;
    if (json.compare(pos, 4, "true") == 0) return true;
    if (json.compare(pos, 5, "false") == 0) return false;
    return defVal;
}

} // namespace RrsAgent
