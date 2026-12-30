// Intentional multi-type native C++ memory & resource leak demo
// Used ONLY for verifying RemoteReleaseSync's integrated Memory Leak Monitor (NOT shipped in releases).

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_stopRequested{false};
HANDLE g_stopEvent = nullptr;
HANDLE g_cycleEvent = nullptr;

std::mutex g_retainMutex;
std::vector<void *> g_leakedHeapBlocks;
std::vector<void *> g_leakedVirtualBlocks;
std::vector<HANDLE> g_leakedEventHandles;
std::vector<HPEN> g_leakedGdiPens;
std::vector<HANDLE> g_leakedThreadHandles;

BOOL WINAPI consoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_stopRequested.store(true);
        if (g_stopEvent) SetEvent(g_stopEvent);
        return TRUE;
    }
    return FALSE;
}

} // namespace

namespace LeakSimulator {

// Type 1: NT Heap continuous leak (captured by WPR HeapSnapshot + HeapParser + PDB)
__declspec(noinline) void *leakNativeHeapBlock(size_t bytes, uint8_t tag)
{
    void *ptr = HeapAlloc(GetProcessHeap(), 0, bytes);
    if (ptr) {
        // Touch every 4 KiB page so Private Commit actually increases immediately
        auto *buf = static_cast<uint8_t *>(ptr);
        for (size_t off = 0; off < bytes; off += 4096) {
            buf[off] = tag;
        }
        std::lock_guard<std::mutex> lk(g_retainMutex);
        g_leakedHeapBlocks.push_back(ptr);
    }
    return ptr;
}

// Type 2: VirtualAlloc large private commit leak (non-heap, caught by Layer 1 Private Large)
__declspec(noinline) void *leakLargeVirtualBlock(size_t bytes)
{
    void *ptr = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (ptr) {
        auto *buf = static_cast<uint8_t *>(ptr);
        for (size_t off = 0; off < bytes; off += 4096) {
            buf[off] = 0x5A;
        }
        std::lock_guard<std::mutex> lk(g_retainMutex);
        g_leakedVirtualBlocks.push_back(ptr);
    }
    return ptr;
}

// Type 3: Kernel Handle leak (caught by Handle alert)
__declspec(noinline) void leakSyncEventHandle()
{
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (h) {
        std::lock_guard<std::mutex> lk(g_retainMutex);
        g_leakedEventHandles.push_back(h);
    }
}

// Type 4: GDI Object leak (caught by GDI alert)
__declspec(noinline) void leakGdiPenObject(int tick)
{
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(tick & 0xFF, (tick * 7) & 0xFF, 180));
    if (pen) {
        std::lock_guard<std::mutex> lk(g_retainMutex);
        g_leakedGdiPens.push_back(pen);
    }
}

// Type 5: Parked Worker Thread leak (caught by Thread alert + Layer 1 module attribution)
DWORD WINAPI parkedWorkerThreadProc(LPVOID)
{
    if (g_stopEvent) {
        WaitForSingleObject(g_stopEvent, INFINITE);
    }
    return 0;
}

__declspec(noinline) void spawnLeakedWorkerThread()
{
    HANDLE th = CreateThread(nullptr, 0, parkedWorkerThreadProc, nullptr, 0, nullptr);
    if (th) {
        std::lock_guard<std::mutex> lk(g_retainMutex);
        g_leakedThreadHandles.push_back(th);
    }
}

} // namespace LeakSimulator

namespace VisionPipeline {

// Realistic business frame processing wrapper so PDB call stack shows clear business ownership
__declspec(noinline) void allocateFrameBuffer(int frameIndex)
{
    constexpr size_t kFrameChunk = 256 * 1024; // 256 KiB per leak tick
    void *p = LeakSimulator::leakNativeHeapBlock(kFrameChunk, static_cast<uint8_t>(frameIndex & 0xFF));
    volatile uintptr_t guard = reinterpret_cast<uintptr_t>(p);
    (void)guard;
}

__declspec(noinline) void runInspectionCycle(int cycleNumber)
{
    // Simulate a temporary scratch buffer (properly freed) + leaked result buffer (2 MiB)
    void *scratch = HeapAlloc(GetProcessHeap(), 0, 4 * 1024 * 1024);
    if (scratch) {
        std::memset(scratch, 0x33, 4 * 1024 * 1024);
    }

    // Intentional cycle leak: 8 x 256 KiB = 2 MiB NT Heap + 4 handles + 2 GDI pens per cycle
    for (int i = 0; i < 8; ++i) {
        LeakSimulator::leakNativeHeapBlock(256 * 1024, static_cast<uint8_t>(0xC0 + (cycleNumber & 0x1F)));
    }
    for (int i = 0; i < 4; ++i) {
        LeakSimulator::leakSyncEventHandle();
    }
    for (int i = 0; i < 2; ++i) {
        LeakSimulator::leakGdiPenObject(cycleNumber * 10 + i);
    }

    Sleep(150);
    if (scratch) {
        HeapFree(GetProcessHeap(), 0, scratch);
    }
}

} // namespace VisionPipeline

namespace ImageCache {

__declspec(noinline) void commitLargeRawTile()
{
    constexpr size_t kTileBytes = 2 * 1024 * 1024; // 2 MiB VirtualAlloc block
    LeakSimulator::leakLargeVirtualBlock(kTileBytes);
}

} // namespace ImageCache

int main(int argc, char *argv[])
{
    int maxSeconds = 120;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
            maxSeconds = std::atoi(argv[++i]);
        }
    }

    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, L"Local\\MemLeakDemo_Stop");
    g_cycleEvent = CreateEventW(nullptr, FALSE, FALSE, L"Local\\MemLeakDemo_CycleTrigger");

    const DWORD pid = GetCurrentProcessId();
    std::printf("[MemLeakDemo] Started PID=%lu, maxSeconds=%d\n", static_cast<unsigned long>(pid), maxSeconds);
    std::fflush(stdout);

    auto startTime = std::chrono::steady_clock::now();
    int tick = 0;
    int cycleNo = 0;

    while (!g_stopRequested.load()) {
        if (g_stopEvent && WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0) {
            break;
        }
        if (g_cycleEvent && WaitForSingleObject(g_cycleEvent, 0) == WAIT_OBJECT_0) {
            ++cycleNo;
            VisionPipeline::runInspectionCycle(cycleNo);
            std::printf("[MemLeakDemo] Completed inspection cycle #%d\n", cycleNo);
            std::fflush(stdout);
        }

        // Every 250ms: 256 KiB NT Heap leak (~1 MiB/s) + 1 handle + 1 GDI pen
        VisionPipeline::allocateFrameBuffer(tick);
        LeakSimulator::leakSyncEventHandle();
        if (tick % 2 == 0) {
            LeakSimulator::leakGdiPenObject(tick);
        }
        // Every 2.5s (10 ticks): 2 MiB VirtualAlloc large private commit leak (up to 40 blocks = 80 MiB)
        if (tick % 10 == 5 && g_leakedVirtualBlocks.size() < 40) {
            ImageCache::commitLargeRawTile();
        }
        // Every 3.0s (12 ticks): 1 leaked worker thread (up to 16 extra threads)
        if (tick % 12 == 6 && g_leakedThreadHandles.size() < 16) {
            LeakSimulator::spawnLeakedWorkerThread();
        }

        ++tick;
        auto elapsedSec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - startTime).count();
        if (maxSeconds > 0 && elapsedSec >= maxSeconds) {
            break;
        }
        Sleep(250);
    }

    // Signal parked threads to exit cleanly when stopping
    if (g_stopEvent) SetEvent(g_stopEvent);
    if (!g_leakedThreadHandles.empty()) {
        WaitForMultipleObjects(
            static_cast<DWORD>(std::min<size_t>(g_leakedThreadHandles.size(), MAXIMUM_WAIT_OBJECTS)),
            g_leakedThreadHandles.data(), TRUE, 2000);
    }
    std::printf("[MemLeakDemo] Exiting cleanly (heapBlocks=%zu, virtualBlocks=%zu, handles=%zu, gdi=%zu, threads=%zu)\n",
                g_leakedHeapBlocks.size(), g_leakedVirtualBlocks.size(),
                g_leakedEventHandles.size(), g_leakedGdiPens.size(), g_leakedThreadHandles.size());
    return 0;
}
