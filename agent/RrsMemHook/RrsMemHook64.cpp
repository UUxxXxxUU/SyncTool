// RrsMemHook64.dll — Lightweight, zero-dependency, quiescently-detachable IAT Hook allocator profiler.
// Supports both Full 0-Loss tracking and Chrome-style Poisson statistical sampling,
// plus pprof-style live baseline diff over a local Named Pipe (\\.\pipe\RrsMemHook_<PID>).

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <psapi.h>
#include <sddl.h>

#include "../common/agent_utils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr int kMaxFrames = 32;
constexpr uint64_t kIdleWatchdogTimeoutMs = 10ULL * 60ULL * 1000ULL; // 10 min orphan auto-quiesce

enum AllocKind : uint8_t {
    KindHeap = 0,
    KindVirtual = 1,
    KindCoTask = 2,
    KindCrt = 3
};

inline const char *kindName(AllocKind k)
{
    switch (k) {
    case KindHeap: return "Heap";
    case KindVirtual: return "VirtualAlloc";
    case KindCoTask: return "CoTaskMem";
    case KindCrt: return "CRT";
    default: return "Other";
    }
}

struct StackKey
{
    AllocKind kind = KindHeap;
    uint8_t depth = 0;
    uintptr_t frames[kMaxFrames]{};

    bool operator==(const StackKey &o) const noexcept
    {
        return kind == o.kind && depth == o.depth
            && std::memcmp(frames, o.frames, depth * sizeof(uintptr_t)) == 0;
    }
};

struct StackKeyHash
{
    size_t operator()(const StackKey &k) const noexcept
    {
        uint64_t h = 14695981039346656037ULL ^ static_cast<uint64_t>(k.kind) ^ (static_cast<uint64_t>(k.depth) << 8);
        for (uint8_t i = 0; i < k.depth; ++i) {
            h ^= static_cast<uint64_t>(k.frames[i]);
            h *= 1099511628211ULL;
        }
        return static_cast<size_t>(h);
    }
};

struct StackAgg
{
    StackKey key;
    std::atomic<int64_t> liveBytes{0};
    std::atomic<int64_t> liveCount{0};
    int64_t baseBytes = 0;
    int64_t baseCount = 0;
    uint64_t oldestTickMs = 0;
};

struct LiveAlloc
{
    int64_t scaledBytes = 0;
    int64_t scaledCount = 1;
    size_t rawSize = 0;
    uint64_t allocTickMs = 0;
    StackAgg *stack = nullptr; // Direct element pointer: avoids lockless std::deque::_Map UAF!
    HANDLE heap = nullptr;
    AllocKind kind = KindHeap;
};

struct StackSnap
{
    StackKey key;
    int64_t liveBytes = 0;
    int64_t liveCount = 0;
    int64_t baseBytes = 0;
    int64_t baseCount = 0;
    uint64_t oldestTickMs = 0;
};

struct PatchedSlot
{
    void **iatEntry = nullptr;
    void *originalFn = nullptr;
    void *hookFn = nullptr;
};

// 64-shard pointer table dramatically reduces lock contention across 80+ worker threads
constexpr size_t kShardCount = 64;
struct AllocShard
{
    SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<uintptr_t, LiveAlloc> map;
};

inline size_t shardIndex(uintptr_t ptr) noexcept
{
    return ((ptr >> 4) ^ (ptr >> 12)) & (kShardCount - 1);
}

// ===== Global state =====
HMODULE g_selfModule = nullptr;
PVOID g_dllNotifyCookie = nullptr;
std::atomic<bool> g_hooksActive{false};
std::atomic<bool> g_detaching{false};
std::atomic<int64_t> g_inAccounting{0};
std::atomic<uint64_t> g_sampleIntervalBytes{0}; // 0 = Full 0-loss; >0 = Poisson unbiased sampling
std::atomic<uint64_t> g_sampleConfigEpoch{1};
std::atomic<uint64_t> g_totalAllocEvents{0};
std::atomic<uint64_t> g_totalFreeEvents{0};
std::atomic<uint64_t> g_lastClientTickMs{0};

SRWLOCK g_stackLock = SRWLOCK_INIT;
SRWLOCK g_patchLock = SRWLOCK_INIT;
SRWLOCK g_modCacheLock = SRWLOCK_INIT;
std::atomic<bool> g_modCacheDirty{true};
std::vector<RrsAgent::ModuleInfo> g_cachedModules;

std::array<AllocShard, kShardCount> g_shards;
std::unordered_map<StackKey, uint32_t, StackKeyHash> g_stackIds;
std::deque<StackAgg> g_stacks; // deque preserves element addresses across push_back
std::vector<PatchedSlot> g_patchedSlots;

// TLS re-entrancy guard (eliminates malloc->HeapAlloc double counting & internal map allocations)
thread_local bool g_inHook = false;
thread_local int64_t g_poissonRemain = 0;
thread_local uint64_t g_rngState = 0;
thread_local uint64_t g_threadSampleEpoch = 0;

struct ScopedInHookFlag
{
    bool prev;
    ScopedInHookFlag() noexcept : prev(g_inHook) { g_inHook = true; }
    ~ScopedInHookFlag() noexcept { g_inHook = prev; }
};

struct ScopedHookCall
{
    bool entered = false;
    ScopedHookCall() noexcept
    {
        if (!g_inHook && g_hooksActive.load(std::memory_order_acquire)) {
            g_inHook = true;
            entered = true;
        }
    }
    ~ScopedHookCall() noexcept
    {
        if (entered) {
            g_inHook = false;
        }
    }
};

// Pin accounting data structures (g_shards / g_stacks) ONLY for microsecond table updates.
// Once g_hooksActive == false, new accounting entries are rejected and g_inAccounting drains in < 1ms,
// even if target threads remain blocked inside slow OS allocators or debuggers.
struct ScopedAccountingPin
{
    bool active = false;
    ScopedAccountingPin() noexcept
    {
        if (!g_hooksActive.load(std::memory_order_acquire)) return;
        g_inAccounting.fetch_add(1, std::memory_order_acq_rel);
        if (!g_hooksActive.load(std::memory_order_acquire)) {
            g_inAccounting.fetch_sub(1, std::memory_order_acq_rel);
            return;
        }
        active = true;
    }
    ~ScopedAccountingPin() noexcept
    {
        if (active) {
            g_inAccounting.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
};

// Fast xorshift64* for Poisson sampling step
uint64_t nextRand() noexcept
{
    if (g_rngState == 0) {
        g_rngState = (static_cast<uint64_t>(GetCurrentThreadId()) << 32) ^ GetTickCount64() ^ 0x9E3779B97F4A7C15ULL;
    }
    uint64_t x = g_rngState;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_rngState = x;
    return x * 2685821657736338717ULL;
}

int64_t drawPoissonStep(uint64_t mean) noexcept
{
    double u = static_cast<double>((nextRand() >> 11) + 1) / static_cast<double>(1ULL << 53);
    if (u <= 1e-12) u = 1e-12;
    const int64_t step = static_cast<int64_t>(-static_cast<double>(mean) * std::log(u));
    return step < 1 ? 1 : step;
}

bool shouldSampleAlloc(size_t bytes, uint64_t *outMean) noexcept
{
    const uint64_t mean = g_sampleIntervalBytes.load(std::memory_order_relaxed);
    if (outMean) *outMean = mean;
    if (mean == 0) return true; // Full 0-loss tracking
    const uint64_t epoch = g_sampleConfigEpoch.load(std::memory_order_relaxed);
    if (g_threadSampleEpoch != epoch) {
        g_threadSampleEpoch = epoch;
        g_poissonRemain = drawPoissonStep(mean); // Unbiased exponential initial offset (eliminates thread first-alloc bias)
    }
    g_poissonRemain -= static_cast<int64_t>(bytes);
    if (g_poissonRemain > 0) return false;
    g_poissonRemain = drawPoissonStep(mean);
    return true;
}

// Chrome SamplingHeapProfiler / TCMalloc exact unbiased Poisson scaling:
// p(s) = 1 - exp(-s / M), scaledCount = 1 / p(s), scaledBytes = s / p(s)
void computePoissonWeights(size_t size, uint64_t mean, int64_t *outBytes, int64_t *outCount) noexcept
{
    if (mean == 0) {
        *outBytes = static_cast<int64_t>(size);
        *outCount = 1;
        return;
    }
    const double rate = static_cast<double>(size) / static_cast<double>(mean);
    const double prob = -std::expm1(-rate);
    const double invP = (prob > 1e-12) ? (1.0 / prob) : (1.0 / 1e-12);
    *outCount = (std::max<int64_t>)(1, static_cast<int64_t>(std::llround(invP)));
    *outBytes = (std::max<int64_t>)(static_cast<int64_t>(size),
                                    static_cast<int64_t>(std::llround(static_cast<double>(size) * invP)));
}

void recordAlloc(void *ptr, size_t size, AllocKind kind, HANDLE hHeap = nullptr)
{
    if (!ptr || size == 0) return;
    ScopedAccountingPin pin;
    if (!pin.active) return;

    g_totalAllocEvents.fetch_add(1, std::memory_order_relaxed);
    uint64_t mean = 0;
    if (!shouldSampleAlloc(size, &mean)) return;

    int64_t scaledBytes = 0, scaledCount = 1;
    computePoissonWeights(size, mean, &scaledBytes, &scaledCount);

    StackKey key;
    key.kind = kind;
    void *rawFrames[kMaxFrames]{};
    // Skip 2 frames: recordAlloc + hook_xxx
    USHORT captured = RtlCaptureStackBackTrace(2, kMaxFrames, rawFrames, nullptr);
    key.depth = static_cast<uint8_t>((std::min<USHORT>)(captured, kMaxFrames));
    for (uint8_t i = 0; i < key.depth; ++i) {
        key.frames[i] = reinterpret_cast<uintptr_t>(rawFrames[i]);
    }

    const uint64_t nowMs = GetTickCount64();

    // Fast shared-lock lookup for existing stack pointer; exclusive lock only on first-time unique stack
    StackAgg *aggPtr = nullptr;
    AcquireSRWLockShared(&g_stackLock);
    auto sit = g_stackIds.find(key);
    if (sit != g_stackIds.end()) {
        aggPtr = &g_stacks[sit->second];
    }
    ReleaseSRWLockShared(&g_stackLock);

    if (!aggPtr) {
        AcquireSRWLockExclusive(&g_stackLock);
        auto it = g_stackIds.find(key);
        if (it == g_stackIds.end()) {
            const uint32_t sid = static_cast<uint32_t>(g_stacks.size());
            g_stackIds.emplace(key, sid);
            g_stacks.emplace_back();
            auto &agg = g_stacks.back();
            agg.key = key;
            agg.oldestTickMs = nowMs;
            aggPtr = &agg;
        } else {
            aggPtr = &g_stacks[it->second];
        }
        ReleaseSRWLockExclusive(&g_stackLock);
    }

    // Insert into sharded pointer table
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    auto &shard = g_shards[shardIndex(addr)];
    LiveAlloc prev{};
    bool hadPrev = false;
    const LiveAlloc nextEntry{scaledBytes, scaledCount, size, nowMs, aggPtr, hHeap, kind};

    AcquireSRWLockExclusive(&shard.lock);
    auto oldIt = shard.map.find(addr);
    if (oldIt != shard.map.end()) {
        prev = oldIt->second;
        hadPrev = true;
        oldIt->second = nextEntry;
    } else {
        shard.map.emplace(addr, nextEntry);
    }
    ReleaseSRWLockExclusive(&shard.lock);

    if (hadPrev && prev.stack) {
        prev.stack->liveBytes.fetch_sub(prev.scaledBytes, std::memory_order_relaxed);
        prev.stack->liveCount.fetch_sub(prev.scaledCount, std::memory_order_relaxed);
    }
    aggPtr->liveBytes.fetch_add(scaledBytes, std::memory_order_relaxed);
    aggPtr->liveCount.fetch_add(scaledCount, std::memory_order_relaxed);
}

void recordFree(void *ptr)
{
    if (!ptr) return;
    ScopedAccountingPin pin;
    if (!pin.active) return;

    g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);

    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    auto &shard = g_shards[shardIndex(addr)];

    // Fast shared-lock check: 99%+ of unsampled frees in Poisson mode return immediately in parallel!
    AcquireSRWLockShared(&shard.lock);
    const bool present = (shard.map.find(addr) != shard.map.end());
    ReleaseSRWLockShared(&shard.lock);
    if (!present) return;

    LiveAlloc removed{};
    bool erased = false;
    AcquireSRWLockExclusive(&shard.lock);
    auto it = shard.map.find(addr);
    if (it != shard.map.end()) {
        removed = it->second;
        shard.map.erase(it);
        erased = true;
    }
    ReleaseSRWLockExclusive(&shard.lock);

    if (erased && removed.stack) {
        removed.stack->liveBytes.fetch_sub(removed.scaledBytes, std::memory_order_relaxed);
        removed.stack->liveCount.fetch_sub(removed.scaledCount, std::memory_order_relaxed);
    }
}

// Detach old entry BEFORE calling underlying realloc (prevents pointer-reuse race if realloc moves block),
// while keeping a copy so failed realloc (returning nullptr) rolls back without losing live accounting!
bool detachAllocForRealloc(void *ptr, LiveAlloc *outSaved)
{
    if (!ptr || !outSaved) return false;
    ScopedAccountingPin pin;
    if (!pin.active) return false;

    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    auto &shard = g_shards[shardIndex(addr)];

    AcquireSRWLockShared(&shard.lock);
    const bool present = (shard.map.find(addr) != shard.map.end());
    ReleaseSRWLockShared(&shard.lock);
    if (!present) return false;

    bool erased = false;
    AcquireSRWLockExclusive(&shard.lock);
    auto it = shard.map.find(addr);
    if (it != shard.map.end()) {
        *outSaved = it->second;
        shard.map.erase(it);
        erased = true;
    }
    ReleaseSRWLockExclusive(&shard.lock);

    if (erased && outSaved->stack) {
        outSaved->stack->liveBytes.fetch_sub(outSaved->scaledBytes, std::memory_order_relaxed);
        outSaved->stack->liveCount.fetch_sub(outSaved->scaledCount, std::memory_order_relaxed);
    }
    return erased;
}

void restoreDetachedAllocIfAbsent(void *ptr, const LiveAlloc &saved)
{
    if (!ptr || !saved.stack) return;
    ScopedAccountingPin pin;
    if (!pin.active) return;

    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    auto &shard = g_shards[shardIndex(addr)];
    bool inserted = false;
    AcquireSRWLockExclusive(&shard.lock);
    if (shard.map.find(addr) == shard.map.end()) {
        shard.map.emplace(addr, saved);
        inserted = true;
    }
    ReleaseSRWLockExclusive(&shard.lock);

    if (inserted) {
        saved.stack->liveBytes.fetch_add(saved.scaledBytes, std::memory_order_relaxed);
        saved.stack->liveCount.fetch_add(saved.scaledCount, std::memory_order_relaxed);
    }
}

void purgeHeapAllocs(HANDLE hHeap, uint64_t maxTickMs)
{
    if (!hHeap) return;
    ScopedAccountingPin pin;
    if (!pin.active) return;

    for (auto &shard : g_shards) {
        std::vector<LiveAlloc> purged;
        AcquireSRWLockExclusive(&shard.lock);
        for (auto it = shard.map.begin(); it != shard.map.end(); ) {
            if (it->second.kind == KindHeap && it->second.heap == hHeap && it->second.allocTickMs <= maxTickMs) {
                purged.push_back(it->second);
                it = shard.map.erase(it);
            } else {
                ++it;
            }
        }
        ReleaseSRWLockExclusive(&shard.lock);
        for (const auto &entry : purged) {
            if (entry.stack) {
                entry.stack->liveBytes.fetch_sub(entry.scaledBytes, std::memory_order_relaxed);
                entry.stack->liveCount.fetch_sub(entry.scaledCount, std::memory_order_relaxed);
            }
        }
    }
}

void purgeVirtualRange(uintptr_t rangeLo, uintptr_t rangeHi, uint64_t maxTickMs)
{
    if (rangeLo == 0 || rangeHi <= rangeLo) return;
    ScopedAccountingPin pin;
    if (!pin.active) return;

    g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);
    for (auto &shard : g_shards) {
        std::vector<LiveAlloc> purged;
        AcquireSRWLockExclusive(&shard.lock);
        for (auto it = shard.map.begin(); it != shard.map.end(); ) {
            if (it->second.kind == KindVirtual && it->second.allocTickMs <= maxTickMs) {
                const uintptr_t blkLo = it->first;
                const uintptr_t blkHi = (UINTPTR_MAX - blkLo < it->second.rawSize)
                    ? UINTPTR_MAX : (blkLo + it->second.rawSize);
                if (blkLo < rangeHi && blkHi > rangeLo) {
                    // Partial MEM_DECOMMIT adjusts remaining bytes; full release/decommit removes block
                    if (blkLo >= rangeLo && blkHi <= rangeHi) {
                        purged.push_back(it->second);
                        it = shard.map.erase(it);
                        continue;
                    }
                    const uintptr_t cutLo = (std::max)(blkLo, rangeLo);
                    const uintptr_t cutHi = (std::min)(blkHi, rangeHi);
                    const size_t cutBytes = static_cast<size_t>(cutHi - cutLo);
                    if (cutBytes > 0 && it->second.rawSize > cutBytes) {
                        const int64_t dropScaled = static_cast<int64_t>(
                            static_cast<double>(it->second.scaledBytes)
                            * (static_cast<double>(cutBytes) / static_cast<double>(it->second.rawSize)));
                        it->second.rawSize -= cutBytes;
                        it->second.scaledBytes = (std::max<int64_t>)(0, it->second.scaledBytes - dropScaled);
                        if (it->second.stack && dropScaled > 0) {
                            it->second.stack->liveBytes.fetch_sub(dropScaled, std::memory_order_relaxed);
                        }
                    }
                }
            }
            ++it;
        }
        ReleaseSRWLockExclusive(&shard.lock);
        for (const auto &entry : purged) {
            if (entry.stack) {
                entry.stack->liveBytes.fetch_sub(entry.scaledBytes, std::memory_order_relaxed);
                entry.stack->liveCount.fetch_sub(entry.scaledCount, std::memory_order_relaxed);
            }
        }
    }
}

// ===== Original function pointers =====
using FnHeapAlloc = LPVOID (WINAPI *)(HANDLE, DWORD, SIZE_T);
using FnHeapReAlloc = LPVOID (WINAPI *)(HANDLE, DWORD, LPVOID, SIZE_T);
using FnHeapFree = BOOL (WINAPI *)(HANDLE, DWORD, LPVOID);
using FnHeapDestroy = BOOL (WINAPI *)(HANDLE);
using FnVirtualAlloc = LPVOID (WINAPI *)(LPVOID, SIZE_T, DWORD, DWORD);
using FnVirtualAllocEx = LPVOID (WINAPI *)(HANDLE, LPVOID, SIZE_T, DWORD, DWORD);
using FnVirtualFree = BOOL (WINAPI *)(LPVOID, SIZE_T, DWORD);
using FnVirtualFreeEx = BOOL (WINAPI *)(HANDLE, LPVOID, SIZE_T, DWORD);
using FnLocalAlloc = HLOCAL (WINAPI *)(UINT, SIZE_T);
using FnLocalReAlloc = HLOCAL (WINAPI *)(HLOCAL, SIZE_T, UINT);
using FnLocalFree = HLOCAL (WINAPI *)(HLOCAL);
using FnGlobalAlloc = HGLOBAL (WINAPI *)(UINT, SIZE_T);
using FnGlobalReAlloc = HGLOBAL (WINAPI *)(HGLOBAL, SIZE_T, UINT);
using FnGlobalFree = HGLOBAL (WINAPI *)(HGLOBAL);
using FnCoTaskMemAlloc = LPVOID (WINAPI *)(SIZE_T);
using FnCoTaskMemRealloc = LPVOID (WINAPI *)(LPVOID, SIZE_T);
using FnCoTaskMemFree = void (WINAPI *)(LPVOID);
using FnMalloc = void *(__cdecl *)(size_t);
using FnCalloc = void *(__cdecl *)(size_t, size_t);
using FnRealloc = void *(__cdecl *)(void *, size_t);
using FnRecalloc = void *(__cdecl *)(void *, size_t, size_t);
using FnFree = void (__cdecl *)(void *);
using FnAlignedMalloc = void *(__cdecl *)(size_t, size_t);
using FnAlignedRealloc = void *(__cdecl *)(void *, size_t, size_t);
using FnAlignedFree = void (__cdecl *)(void *);

FnHeapAlloc g_origHeapAlloc = nullptr;
FnHeapReAlloc g_origHeapReAlloc = nullptr;
FnHeapFree g_origHeapFree = nullptr;
FnHeapDestroy g_origHeapDestroy = nullptr;
FnVirtualAlloc g_origVirtualAlloc = nullptr;
FnVirtualAllocEx g_origVirtualAllocEx = nullptr;
FnVirtualFree g_origVirtualFree = nullptr;
FnVirtualFreeEx g_origVirtualFreeEx = nullptr;
FnLocalAlloc g_origLocalAlloc = nullptr;
FnLocalReAlloc g_origLocalReAlloc = nullptr;
FnLocalFree g_origLocalFree = nullptr;
FnGlobalAlloc g_origGlobalAlloc = nullptr;
FnGlobalReAlloc g_origGlobalReAlloc = nullptr;
FnGlobalFree g_origGlobalFree = nullptr;
FnCoTaskMemAlloc g_origCoTaskMemAlloc = nullptr;
FnCoTaskMemRealloc g_origCoTaskMemRealloc = nullptr;
FnCoTaskMemFree g_origCoTaskMemFree = nullptr;

// Release Universal CRT (ucrtbase.dll)
FnMalloc g_origMalloc = nullptr;
FnCalloc g_origCalloc = nullptr;
FnRealloc g_origRealloc = nullptr;
FnRecalloc g_origRecalloc = nullptr;
FnFree g_origFree = nullptr;
FnAlignedMalloc g_origAlignedMalloc = nullptr;
FnAlignedRealloc g_origAlignedRealloc = nullptr;
FnAlignedFree g_origAlignedFree = nullptr;

// Debug Universal CRT (ucrtbased.dll) — strictly isolated from ucrtbase.dll!
FnMalloc g_origDbgMalloc = nullptr;
FnCalloc g_origDbgCalloc = nullptr;
FnRealloc g_origDbgRealloc = nullptr;
FnRecalloc g_origDbgRecalloc = nullptr;
FnFree g_origDbgFree = nullptr;
FnAlignedMalloc g_origDbgAlignedMalloc = nullptr;
FnAlignedRealloc g_origDbgAlignedRealloc = nullptr;
FnAlignedFree g_origDbgAlignedFree = nullptr;

// ===== Hook wrappers =====
LPVOID WINAPI hook_HeapAlloc(HANDLE hHeap, DWORD dwFlags, SIZE_T dwBytes)
{
    ScopedHookCall sc;
    LPVOID p = g_origHeapAlloc(hHeap, dwFlags, dwBytes);
    if (sc.entered && p) recordAlloc(p, dwBytes, KindHeap, hHeap);
    return p;
}

LPVOID WINAPI hook_HeapReAlloc(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem, SIZE_T dwBytes)
{
    ScopedHookCall sc;
    LiveAlloc saved{};
    const bool hadOld = (sc.entered && lpMem) ? detachAllocForRealloc(lpMem, &saved) : false;
    if (hadOld) g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);
    LPVOID p = g_origHeapReAlloc(hHeap, dwFlags, lpMem, dwBytes);
    if (sc.entered) {
        if (p) {
            recordAlloc(p, dwBytes, KindHeap, hHeap);
        } else if (hadOld) {
            restoreDetachedAllocIfAbsent(lpMem, saved);
        }
    }
    return p;
}

BOOL WINAPI hook_HeapFree(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem)
{
    ScopedHookCall sc;
    if (sc.entered && lpMem) recordFree(lpMem);
    return g_origHeapFree(hHeap, dwFlags, lpMem);
}

BOOL WINAPI hook_HeapDestroy(HANDLE hHeap)
{
    ScopedHookCall sc;
    const uint64_t tickBefore = GetTickCount64();
    BOOL ok = g_origHeapDestroy(hHeap);
    if (sc.entered && ok && hHeap) {
        purgeHeapAllocs(hHeap, tickBefore);
    }
    return ok;
}

LPVOID WINAPI hook_VirtualAlloc(LPVOID lpAddress, SIZE_T dwSize, DWORD flAllocationType, DWORD flProtect)
{
    ScopedHookCall sc;
    LPVOID p = g_origVirtualAlloc(lpAddress, dwSize, flAllocationType, flProtect);
    if (sc.entered && p && (flAllocationType & MEM_COMMIT)) recordAlloc(p, dwSize, KindVirtual);
    return p;
}

LPVOID WINAPI hook_VirtualAllocEx(HANDLE hProc, LPVOID lpAddress, SIZE_T dwSize, DWORD flAllocationType, DWORD flProtect)
{
    ScopedHookCall sc;
    LPVOID p = g_origVirtualAllocEx(hProc, lpAddress, dwSize, flAllocationType, flProtect);
    if (sc.entered && p && hProc == GetCurrentProcess() && (flAllocationType & MEM_COMMIT)) {
        recordAlloc(p, dwSize, KindVirtual);
    }
    return p;
}

void queryVirtualAllocationSpan(LPVOID lpAddress, uintptr_t *outLo, uintptr_t *outHi)
{
    const uintptr_t base = reinterpret_cast<uintptr_t>(lpAddress);
    *outLo = base;
    *outHi = base + 4096;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(lpAddress, &mbi, sizeof(mbi)) == 0) return;
    if (reinterpret_cast<uintptr_t>(mbi.AllocationBase) != base) return;
    uintptr_t cur = base;
    while (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        if (reinterpret_cast<uintptr_t>(mbi.AllocationBase) != base || mbi.State == MEM_FREE) break;
        const uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= cur) break;
        cur = next;
    }
    if (cur > base) *outHi = cur;
}

BOOL WINAPI hook_VirtualFree(LPVOID lpAddress, SIZE_T dwSize, DWORD dwFreeType)
{
    ScopedHookCall sc;
    uintptr_t rangeLo = 0, rangeHi = 0;
    if (sc.entered && lpAddress) {
        if ((dwFreeType & MEM_RELEASE) && dwSize == 0) {
            queryVirtualAllocationSpan(lpAddress, &rangeLo, &rangeHi);
        } else if ((dwFreeType & MEM_DECOMMIT) && dwSize > 0) {
            rangeLo = reinterpret_cast<uintptr_t>(lpAddress);
            rangeHi = rangeLo + dwSize;
        }
    }
    const uint64_t tickBefore = GetTickCount64();
    BOOL ok = g_origVirtualFree(lpAddress, dwSize, dwFreeType);
    if (sc.entered && ok && rangeHi > rangeLo) {
        purgeVirtualRange(rangeLo, rangeHi, tickBefore);
    }
    return ok;
}

BOOL WINAPI hook_VirtualFreeEx(HANDLE hProc, LPVOID lpAddress, SIZE_T dwSize, DWORD dwFreeType)
{
    ScopedHookCall sc;
    uintptr_t rangeLo = 0, rangeHi = 0;
    const bool isSelf = (hProc == GetCurrentProcess());
    if (sc.entered && isSelf && lpAddress) {
        if ((dwFreeType & MEM_RELEASE) && dwSize == 0) {
            queryVirtualAllocationSpan(lpAddress, &rangeLo, &rangeHi);
        } else if ((dwFreeType & MEM_DECOMMIT) && dwSize > 0) {
            rangeLo = reinterpret_cast<uintptr_t>(lpAddress);
            rangeHi = rangeLo + dwSize;
        }
    }
    const uint64_t tickBefore = GetTickCount64();
    BOOL ok = g_origVirtualFreeEx(hProc, lpAddress, dwSize, dwFreeType);
    if (sc.entered && isSelf && ok && rangeHi > rangeLo) {
        purgeVirtualRange(rangeLo, rangeHi, tickBefore);
    }
    return ok;
}

HLOCAL WINAPI hook_LocalAlloc(UINT uFlags, SIZE_T uBytes)
{
    ScopedHookCall sc;
    HLOCAL p = g_origLocalAlloc(uFlags, uBytes);
    if (sc.entered && p) recordAlloc(p, uBytes, KindHeap);
    return p;
}

HLOCAL WINAPI hook_LocalReAlloc(HLOCAL hMem, SIZE_T uBytes, UINT uFlags)
{
    ScopedHookCall sc;
    LiveAlloc saved{};
    const bool hadOld = (sc.entered && hMem) ? detachAllocForRealloc(hMem, &saved) : false;
    if (hadOld) g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);
    HLOCAL p = g_origLocalReAlloc(hMem, uBytes, uFlags);
    if (sc.entered) {
        if (p) recordAlloc(p, uBytes, KindHeap);
        else if (hadOld) restoreDetachedAllocIfAbsent(hMem, saved);
    }
    return p;
}

HLOCAL WINAPI hook_LocalFree(HLOCAL hMem)
{
    ScopedHookCall sc;
    if (sc.entered && hMem) recordFree(hMem);
    return g_origLocalFree(hMem);
}

HGLOBAL WINAPI hook_GlobalAlloc(UINT uFlags, SIZE_T dwBytes)
{
    ScopedHookCall sc;
    HGLOBAL p = g_origGlobalAlloc(uFlags, dwBytes);
    if (sc.entered && p) recordAlloc(p, dwBytes, KindHeap);
    return p;
}

HGLOBAL WINAPI hook_GlobalReAlloc(HGLOBAL hMem, SIZE_T dwBytes, UINT uFlags)
{
    ScopedHookCall sc;
    LiveAlloc saved{};
    const bool hadOld = (sc.entered && hMem) ? detachAllocForRealloc(hMem, &saved) : false;
    if (hadOld) g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);
    HGLOBAL p = g_origGlobalReAlloc(hMem, dwBytes, uFlags);
    if (sc.entered) {
        if (p) recordAlloc(p, dwBytes, KindHeap);
        else if (hadOld) restoreDetachedAllocIfAbsent(hMem, saved);
    }
    return p;
}

HGLOBAL WINAPI hook_GlobalFree(HGLOBAL hMem)
{
    ScopedHookCall sc;
    if (sc.entered && hMem) recordFree(hMem);
    return g_origGlobalFree(hMem);
}

LPVOID WINAPI hook_CoTaskMemAlloc(SIZE_T cb)
{
    ScopedHookCall sc;
    LPVOID p = g_origCoTaskMemAlloc(cb);
    if (sc.entered && p) recordAlloc(p, cb, KindCoTask);
    return p;
}

LPVOID WINAPI hook_CoTaskMemRealloc(LPVOID pv, SIZE_T cb)
{
    ScopedHookCall sc;
    LiveAlloc saved{};
    const bool hadOld = (sc.entered && pv) ? detachAllocForRealloc(pv, &saved) : false;
    if (hadOld) g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);
    LPVOID p = g_origCoTaskMemRealloc(pv, cb);
    if (sc.entered) {
        if (p) {
            recordAlloc(p, cb, KindCoTask);
        } else if (cb != 0 && hadOld) {
            restoreDetachedAllocIfAbsent(pv, saved);
        }
    }
    return p;
}

void WINAPI hook_CoTaskMemFree(LPVOID pv)
{
    ScopedHookCall sc;
    if (sc.entered && pv) recordFree(pv);
    g_origCoTaskMemFree(pv);
}

// Release UCRT wrappers
void *__cdecl hook_malloc(size_t size)
{
    ScopedHookCall sc;
    void *p = g_origMalloc(size);
    if (sc.entered && p) recordAlloc(p, size, KindCrt);
    return p;
}

void *__cdecl hook_calloc(size_t count, size_t size)
{
    ScopedHookCall sc;
    void *p = g_origCalloc(count, size);
    if (sc.entered && p) recordAlloc(p, count * size, KindCrt);
    return p;
}

void *__cdecl hook_realloc(void *ptr, size_t size)
{
    ScopedHookCall sc;
    LiveAlloc saved{};
    const bool hadOld = (sc.entered && ptr) ? detachAllocForRealloc(ptr, &saved) : false;
    if (hadOld) g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);
    void *p = g_origRealloc(ptr, size);
    if (sc.entered) {
        if (p && size > 0) {
            recordAlloc(p, size, KindCrt);
        } else if (!p && size > 0 && hadOld) {
            restoreDetachedAllocIfAbsent(ptr, saved);
        }
    }
    return p;
}

void *__cdecl hook_recalloc(void *ptr, size_t count, size_t size)
{
    ScopedHookCall sc;
    LiveAlloc saved{};
    const bool hadOld = (sc.entered && ptr) ? detachAllocForRealloc(ptr, &saved) : false;
    if (hadOld) g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);
    void *p = g_origRecalloc(ptr, count, size);
    const size_t total = count * size;
    if (sc.entered) {
        if (p && total > 0) {
            recordAlloc(p, total, KindCrt);
        } else if (!p && total > 0 && hadOld) {
            restoreDetachedAllocIfAbsent(ptr, saved);
        }
    }
    return p;
}

void __cdecl hook_free(void *ptr)
{
    ScopedHookCall sc;
    if (sc.entered && ptr) recordFree(ptr);
    g_origFree(ptr);
}

void *__cdecl hook_aligned_malloc(size_t size, size_t alignment)
{
    ScopedHookCall sc;
    void *p = g_origAlignedMalloc(size, alignment);
    if (sc.entered && p) recordAlloc(p, size, KindCrt);
    return p;
}

void *__cdecl hook_aligned_realloc(void *ptr, size_t size, size_t alignment)
{
    ScopedHookCall sc;
    LiveAlloc saved{};
    const bool hadOld = (sc.entered && ptr) ? detachAllocForRealloc(ptr, &saved) : false;
    if (hadOld) g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);
    void *p = g_origAlignedRealloc(ptr, size, alignment);
    if (sc.entered) {
        if (p && size > 0) {
            recordAlloc(p, size, KindCrt);
        } else if (!p && size > 0 && hadOld) {
            restoreDetachedAllocIfAbsent(ptr, saved);
        }
    }
    return p;
}

void __cdecl hook_aligned_free(void *ptr)
{
    ScopedHookCall sc;
    if (sc.entered && ptr) recordFree(ptr);
    g_origAlignedFree(ptr);
}

// Debug UCRT (ucrtbased.dll) isolated wrappers
void *__cdecl hook_dbg_malloc(size_t size)
{
    ScopedHookCall sc;
    void *p = g_origDbgMalloc(size);
    if (sc.entered && p) recordAlloc(p, size, KindCrt);
    return p;
}

void *__cdecl hook_dbg_calloc(size_t count, size_t size)
{
    ScopedHookCall sc;
    void *p = g_origDbgCalloc(count, size);
    if (sc.entered && p) recordAlloc(p, count * size, KindCrt);
    return p;
}

void *__cdecl hook_dbg_realloc(void *ptr, size_t size)
{
    ScopedHookCall sc;
    LiveAlloc saved{};
    const bool hadOld = (sc.entered && ptr) ? detachAllocForRealloc(ptr, &saved) : false;
    if (hadOld) g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);
    void *p = g_origDbgRealloc(ptr, size);
    if (sc.entered) {
        if (p && size > 0) recordAlloc(p, size, KindCrt);
        else if (!p && size > 0 && hadOld) restoreDetachedAllocIfAbsent(ptr, saved);
    }
    return p;
}

void *__cdecl hook_dbg_recalloc(void *ptr, size_t count, size_t size)
{
    ScopedHookCall sc;
    LiveAlloc saved{};
    const bool hadOld = (sc.entered && ptr) ? detachAllocForRealloc(ptr, &saved) : false;
    if (hadOld) g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);
    void *p = g_origDbgRecalloc(ptr, count, size);
    const size_t total = count * size;
    if (sc.entered) {
        if (p && total > 0) recordAlloc(p, total, KindCrt);
        else if (!p && total > 0 && hadOld) restoreDetachedAllocIfAbsent(ptr, saved);
    }
    return p;
}

void __cdecl hook_dbg_free(void *ptr)
{
    ScopedHookCall sc;
    if (sc.entered && ptr) recordFree(ptr);
    g_origDbgFree(ptr);
}

void *__cdecl hook_dbg_aligned_malloc(size_t size, size_t alignment)
{
    ScopedHookCall sc;
    void *p = g_origDbgAlignedMalloc(size, alignment);
    if (sc.entered && p) recordAlloc(p, size, KindCrt);
    return p;
}

void *__cdecl hook_dbg_aligned_realloc(void *ptr, size_t size, size_t alignment)
{
    ScopedHookCall sc;
    LiveAlloc saved{};
    const bool hadOld = (sc.entered && ptr) ? detachAllocForRealloc(ptr, &saved) : false;
    if (hadOld) g_totalFreeEvents.fetch_add(1, std::memory_order_relaxed);
    void *p = g_origDbgAlignedRealloc(ptr, size, alignment);
    if (sc.entered) {
        if (p && size > 0) recordAlloc(p, size, KindCrt);
        else if (!p && size > 0 && hadOld) restoreDetachedAllocIfAbsent(ptr, saved);
    }
    return p;
}

void __cdecl hook_dbg_aligned_free(void *ptr)
{
    ScopedHookCall sc;
    if (sc.entered && ptr) recordFree(ptr);
    g_origDbgAlignedFree(ptr);
}

// ===== IAT Patching =====
bool shouldSkipModuleForIat(HMODULE mod)
{
    if (!mod || mod == g_selfModule) return true;
    wchar_t wpath[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(mod, wpath, static_cast<DWORD>(std::size(wpath)));
    if (n == 0) return true;
    std::string lower = RrsAgent::toLowerAscii(RrsAgent::leafNameUtf8(RrsAgent::wideToUtf8(wpath, static_cast<int>(n))));
    // Never patch OS core kernel/CRT loader modules themselves (avoids deadlock & internal noise).
    // Note: vcruntime140(d).dll IS allowed so MSVC /MD(/MDd) operator new -> ucrtbase(d)!malloc is captured safely,
    // while legacy CRTs (msvcr120/msvcr110/msvcrt) are strictly skipped to prevent cross-CRT heap mismatch.
    return lower == "ntdll.dll" || lower == "kernel32.dll" || lower == "kernelbase.dll"
        || lower == "dbghelp.dll" || lower == "dbgcore.dll"
        || lower == "ucrtbase.dll" || lower == "ucrtbased.dll"
        || lower == "msvcrt.dll"
        || lower.rfind("msvcr", 0) == 0
        || lower == "combase.dll" || lower == "ole32.dll" || lower == "rpcrt4.dll"
        || lower == "sechost.dll" || lower == "advapi32.dll";
}

enum class ImportDllGroup {
    None,
    KernelHeapMem,
    OleCom,
    UcrtHeap,
    UcrtDebugHeap
};

ImportDllGroup classifyImportDll(const char *dllName)
{
    if (!dllName || !dllName[0]) return ImportDllGroup::None;
    const std::string lower = RrsAgent::toLowerAscii(dllName);
    if (lower == "kernel32.dll" || lower == "kernelbase.dll"
        || lower.rfind("api-ms-win-core-heap-", 0) == 0
        || lower.rfind("api-ms-win-core-memory-", 0) == 0) {
        return ImportDllGroup::KernelHeapMem;
    }
    if (lower == "ole32.dll" || lower == "combase.dll"
        || lower.rfind("api-ms-win-core-com-", 0) == 0) {
        return ImportDllGroup::OleCom;
    }
    // Strictly isolate Release Universal CRT vs Debug Universal CRT; NEVER redirect legacy CRTs!
    if (lower == "ucrtbase.dll" || lower.rfind("api-ms-win-crt-heap-", 0) == 0) {
        return ImportDllGroup::UcrtHeap;
    }
    if (lower == "ucrtbased.dll") {
        return ImportDllGroup::UcrtDebugHeap;
    }
    return ImportDllGroup::None;
}

void *lookupHookReplacement(ImportDllGroup group, const char *funcName, void *currentTarget)
{
    if (!funcName || !currentTarget) return nullptr;
    if (group == ImportDllGroup::KernelHeapMem) {
        if (std::strcmp(funcName, "HeapAlloc") == 0) { if (!g_origHeapAlloc) g_origHeapAlloc = reinterpret_cast<FnHeapAlloc>(currentTarget); return reinterpret_cast<void *>(&hook_HeapAlloc); }
        if (std::strcmp(funcName, "HeapReAlloc") == 0) { if (!g_origHeapReAlloc) g_origHeapReAlloc = reinterpret_cast<FnHeapReAlloc>(currentTarget); return reinterpret_cast<void *>(&hook_HeapReAlloc); }
        if (std::strcmp(funcName, "HeapFree") == 0) { if (!g_origHeapFree) g_origHeapFree = reinterpret_cast<FnHeapFree>(currentTarget); return reinterpret_cast<void *>(&hook_HeapFree); }
        if (std::strcmp(funcName, "HeapDestroy") == 0) { if (!g_origHeapDestroy) g_origHeapDestroy = reinterpret_cast<FnHeapDestroy>(currentTarget); return reinterpret_cast<void *>(&hook_HeapDestroy); }
        if (std::strcmp(funcName, "VirtualAlloc") == 0) { if (!g_origVirtualAlloc) g_origVirtualAlloc = reinterpret_cast<FnVirtualAlloc>(currentTarget); return reinterpret_cast<void *>(&hook_VirtualAlloc); }
        if (std::strcmp(funcName, "VirtualAllocEx") == 0) { if (!g_origVirtualAllocEx) g_origVirtualAllocEx = reinterpret_cast<FnVirtualAllocEx>(currentTarget); return reinterpret_cast<void *>(&hook_VirtualAllocEx); }
        if (std::strcmp(funcName, "VirtualFree") == 0) { if (!g_origVirtualFree) g_origVirtualFree = reinterpret_cast<FnVirtualFree>(currentTarget); return reinterpret_cast<void *>(&hook_VirtualFree); }
        if (std::strcmp(funcName, "VirtualFreeEx") == 0) { if (!g_origVirtualFreeEx) g_origVirtualFreeEx = reinterpret_cast<FnVirtualFreeEx>(currentTarget); return reinterpret_cast<void *>(&hook_VirtualFreeEx); }
        if (std::strcmp(funcName, "LocalAlloc") == 0) { if (!g_origLocalAlloc) g_origLocalAlloc = reinterpret_cast<FnLocalAlloc>(currentTarget); return reinterpret_cast<void *>(&hook_LocalAlloc); }
        if (std::strcmp(funcName, "LocalReAlloc") == 0) { if (!g_origLocalReAlloc) g_origLocalReAlloc = reinterpret_cast<FnLocalReAlloc>(currentTarget); return reinterpret_cast<void *>(&hook_LocalReAlloc); }
        if (std::strcmp(funcName, "LocalFree") == 0) { if (!g_origLocalFree) g_origLocalFree = reinterpret_cast<FnLocalFree>(currentTarget); return reinterpret_cast<void *>(&hook_LocalFree); }
        if (std::strcmp(funcName, "GlobalAlloc") == 0) { if (!g_origGlobalAlloc) g_origGlobalAlloc = reinterpret_cast<FnGlobalAlloc>(currentTarget); return reinterpret_cast<void *>(&hook_GlobalAlloc); }
        if (std::strcmp(funcName, "GlobalReAlloc") == 0) { if (!g_origGlobalReAlloc) g_origGlobalReAlloc = reinterpret_cast<FnGlobalReAlloc>(currentTarget); return reinterpret_cast<void *>(&hook_GlobalReAlloc); }
        if (std::strcmp(funcName, "GlobalFree") == 0) { if (!g_origGlobalFree) g_origGlobalFree = reinterpret_cast<FnGlobalFree>(currentTarget); return reinterpret_cast<void *>(&hook_GlobalFree); }
        return nullptr;
    }
    if (group == ImportDllGroup::OleCom) {
        if (std::strcmp(funcName, "CoTaskMemAlloc") == 0) { if (!g_origCoTaskMemAlloc) g_origCoTaskMemAlloc = reinterpret_cast<FnCoTaskMemAlloc>(currentTarget); return reinterpret_cast<void *>(&hook_CoTaskMemAlloc); }
        if (std::strcmp(funcName, "CoTaskMemRealloc") == 0) { if (!g_origCoTaskMemRealloc) g_origCoTaskMemRealloc = reinterpret_cast<FnCoTaskMemRealloc>(currentTarget); return reinterpret_cast<void *>(&hook_CoTaskMemRealloc); }
        if (std::strcmp(funcName, "CoTaskMemFree") == 0) { if (!g_origCoTaskMemFree) g_origCoTaskMemFree = reinterpret_cast<FnCoTaskMemFree>(currentTarget); return reinterpret_cast<void *>(&hook_CoTaskMemFree); }
        return nullptr;
    }
    if (group == ImportDllGroup::UcrtHeap) {
        if (std::strcmp(funcName, "malloc") == 0) { if (!g_origMalloc) g_origMalloc = reinterpret_cast<FnMalloc>(currentTarget); return reinterpret_cast<void *>(&hook_malloc); }
        if (std::strcmp(funcName, "calloc") == 0) { if (!g_origCalloc) g_origCalloc = reinterpret_cast<FnCalloc>(currentTarget); return reinterpret_cast<void *>(&hook_calloc); }
        if (std::strcmp(funcName, "realloc") == 0) { if (!g_origRealloc) g_origRealloc = reinterpret_cast<FnRealloc>(currentTarget); return reinterpret_cast<void *>(&hook_realloc); }
        if (std::strcmp(funcName, "_recalloc") == 0) { if (!g_origRecalloc) g_origRecalloc = reinterpret_cast<FnRecalloc>(currentTarget); return reinterpret_cast<void *>(&hook_recalloc); }
        if (std::strcmp(funcName, "free") == 0) { if (!g_origFree) g_origFree = reinterpret_cast<FnFree>(currentTarget); return reinterpret_cast<void *>(&hook_free); }
        if (std::strcmp(funcName, "_aligned_malloc") == 0) { if (!g_origAlignedMalloc) g_origAlignedMalloc = reinterpret_cast<FnAlignedMalloc>(currentTarget); return reinterpret_cast<void *>(&hook_aligned_malloc); }
        if (std::strcmp(funcName, "_aligned_realloc") == 0) { if (!g_origAlignedRealloc) g_origAlignedRealloc = reinterpret_cast<FnAlignedRealloc>(currentTarget); return reinterpret_cast<void *>(&hook_aligned_realloc); }
        if (std::strcmp(funcName, "_aligned_free") == 0) { if (!g_origAlignedFree) g_origAlignedFree = reinterpret_cast<FnAlignedFree>(currentTarget); return reinterpret_cast<void *>(&hook_aligned_free); }
        return nullptr;
    }
    if (group == ImportDllGroup::UcrtDebugHeap) {
        if (std::strcmp(funcName, "malloc") == 0) { if (!g_origDbgMalloc) g_origDbgMalloc = reinterpret_cast<FnMalloc>(currentTarget); return reinterpret_cast<void *>(&hook_dbg_malloc); }
        if (std::strcmp(funcName, "calloc") == 0) { if (!g_origDbgCalloc) g_origDbgCalloc = reinterpret_cast<FnCalloc>(currentTarget); return reinterpret_cast<void *>(&hook_dbg_calloc); }
        if (std::strcmp(funcName, "realloc") == 0) { if (!g_origDbgRealloc) g_origDbgRealloc = reinterpret_cast<FnRealloc>(currentTarget); return reinterpret_cast<void *>(&hook_dbg_realloc); }
        if (std::strcmp(funcName, "_recalloc") == 0) { if (!g_origDbgRecalloc) g_origDbgRecalloc = reinterpret_cast<FnRecalloc>(currentTarget); return reinterpret_cast<void *>(&hook_dbg_recalloc); }
        if (std::strcmp(funcName, "free") == 0) { if (!g_origDbgFree) g_origDbgFree = reinterpret_cast<FnFree>(currentTarget); return reinterpret_cast<void *>(&hook_dbg_free); }
        if (std::strcmp(funcName, "_aligned_malloc") == 0) { if (!g_origDbgAlignedMalloc) g_origDbgAlignedMalloc = reinterpret_cast<FnAlignedMalloc>(currentTarget); return reinterpret_cast<void *>(&hook_dbg_aligned_malloc); }
        if (std::strcmp(funcName, "_aligned_realloc") == 0) { if (!g_origDbgAlignedRealloc) g_origDbgAlignedRealloc = reinterpret_cast<FnAlignedRealloc>(currentTarget); return reinterpret_cast<void *>(&hook_dbg_aligned_realloc); }
        if (std::strcmp(funcName, "_aligned_free") == 0) { if (!g_origDbgAlignedFree) g_origDbgAlignedFree = reinterpret_cast<FnAlignedFree>(currentTarget); return reinterpret_cast<void *>(&hook_dbg_aligned_free); }
        return nullptr;
    }
    return nullptr;
}

void patchModuleIat(HMODULE mod)
{
    if (shouldSkipModuleForIat(mod)) return;
    auto *base = reinterpret_cast<uint8_t *>(mod);
    auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto *nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    const auto &impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0 || impDir.Size == 0) return;

    AcquireSRWLockExclusive(&g_patchLock);
    auto *desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + impDir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        if (desc->OriginalFirstThunk == 0 || desc->FirstThunk == 0) continue;
        const char *impDllName = reinterpret_cast<const char *>(base + desc->Name);
        const ImportDllGroup group = classifyImportDll(impDllName);
        if (group == ImportDllGroup::None) continue;

        auto *origThunk = reinterpret_cast<IMAGE_THUNK_DATA *>(base + desc->OriginalFirstThunk);
        auto *iatThunk = reinterpret_cast<IMAGE_THUNK_DATA *>(base + desc->FirstThunk);
        for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            auto *byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + origThunk->u1.AddressOfData);
            void **slot = reinterpret_cast<void **>(&iatThunk->u1.Function);
            void *curFn = *slot;
            void *replacement = lookupHookReplacement(group, reinterpret_cast<const char *>(byName->Name), curFn);
            if (!replacement || curFn == replacement) continue;

            DWORD oldProt = 0;
            if (VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &oldProt)) {
                void *prev = InterlockedExchangePointer(slot, replacement);
                DWORD dummy = 0;
                VirtualProtect(slot, sizeof(void *), oldProt, &dummy);
                g_patchedSlots.push_back({slot, prev, replacement});
            }
        }
    }
    ReleaseSRWLockExclusive(&g_patchLock);
}

// Dynamic DLL load/unload notification (ntdll!LdrRegisterDllNotification)
struct LdrUnicodeString
{
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};

struct LdrDllNotificationData
{
    ULONG Flags;
    const LdrUnicodeString *FullDllName;
    const LdrUnicodeString *BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
};

using FnLdrDllNotification = VOID (CALLBACK *)(ULONG, const LdrDllNotificationData *, PVOID);
using FnLdrRegisterDllNotification = LONG (NTAPI *)(ULONG, FnLdrDllNotification, PVOID, PVOID *);
using FnLdrUnregisterDllNotification = LONG (NTAPI *)(PVOID);

VOID CALLBACK onDllNotification(ULONG reason, const LdrDllNotificationData *data, PVOID)
{
    if (!data || !data->DllBase) return;
    ScopedInHookFlag guard;
    g_modCacheDirty.store(true, std::memory_order_release);

    if (reason == 1 /* LDR_DLL_NOTIFICATION_REASON_LOADED */) {
        if (g_hooksActive.load(std::memory_order_acquire)) {
            patchModuleIat(reinterpret_cast<HMODULE>(data->DllBase));
        }
    } else if (reason == 2 /* LDR_DLL_NOTIFICATION_REASON_UNLOADED */) {
        const uintptr_t lo = reinterpret_cast<uintptr_t>(data->DllBase);
        const uintptr_t hi = lo + static_cast<uintptr_t>(data->SizeOfImage);
        AcquireSRWLockExclusive(&g_patchLock);
        g_patchedSlots.erase(
            std::remove_if(g_patchedSlots.begin(), g_patchedSlots.end(), [lo, hi](const PatchedSlot &ps) {
                const uintptr_t p = reinterpret_cast<uintptr_t>(ps.iatEntry);
                return p >= lo && p < hi;
            }),
            g_patchedSlots.end());
        ReleaseSRWLockExclusive(&g_patchLock);
    }
}

void installAllIatHooks()
{
    if (g_hooksActive.load(std::memory_order_acquire)) return;
    ScopedInHookFlag guard;

    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (k32) {
        g_origHeapAlloc = reinterpret_cast<FnHeapAlloc>(GetProcAddress(k32, "HeapAlloc"));
        g_origHeapReAlloc = reinterpret_cast<FnHeapReAlloc>(GetProcAddress(k32, "HeapReAlloc"));
        g_origHeapFree = reinterpret_cast<FnHeapFree>(GetProcAddress(k32, "HeapFree"));
        g_origHeapDestroy = reinterpret_cast<FnHeapDestroy>(GetProcAddress(k32, "HeapDestroy"));
        g_origVirtualAlloc = reinterpret_cast<FnVirtualAlloc>(GetProcAddress(k32, "VirtualAlloc"));
        g_origVirtualAllocEx = reinterpret_cast<FnVirtualAllocEx>(GetProcAddress(k32, "VirtualAllocEx"));
        g_origVirtualFree = reinterpret_cast<FnVirtualFree>(GetProcAddress(k32, "VirtualFree"));
        g_origVirtualFreeEx = reinterpret_cast<FnVirtualFreeEx>(GetProcAddress(k32, "VirtualFreeEx"));
        g_origLocalAlloc = reinterpret_cast<FnLocalAlloc>(GetProcAddress(k32, "LocalAlloc"));
        g_origLocalReAlloc = reinterpret_cast<FnLocalReAlloc>(GetProcAddress(k32, "LocalReAlloc"));
        g_origLocalFree = reinterpret_cast<FnLocalFree>(GetProcAddress(k32, "LocalFree"));
        g_origGlobalAlloc = reinterpret_cast<FnGlobalAlloc>(GetProcAddress(k32, "GlobalAlloc"));
        g_origGlobalReAlloc = reinterpret_cast<FnGlobalReAlloc>(GetProcAddress(k32, "GlobalReAlloc"));
        g_origGlobalFree = reinterpret_cast<FnGlobalFree>(GetProcAddress(k32, "GlobalFree"));
    }
    if (HMODULE ole = GetModuleHandleW(L"ole32.dll")) {
        g_origCoTaskMemAlloc = reinterpret_cast<FnCoTaskMemAlloc>(GetProcAddress(ole, "CoTaskMemAlloc"));
        g_origCoTaskMemRealloc = reinterpret_cast<FnCoTaskMemRealloc>(GetProcAddress(ole, "CoTaskMemRealloc"));
        g_origCoTaskMemFree = reinterpret_cast<FnCoTaskMemFree>(GetProcAddress(ole, "CoTaskMemFree"));
    }
    if (HMODULE ucrt = GetModuleHandleW(L"ucrtbase.dll")) {
        g_origMalloc = reinterpret_cast<FnMalloc>(GetProcAddress(ucrt, "malloc"));
        g_origCalloc = reinterpret_cast<FnCalloc>(GetProcAddress(ucrt, "calloc"));
        g_origRealloc = reinterpret_cast<FnRealloc>(GetProcAddress(ucrt, "realloc"));
        g_origRecalloc = reinterpret_cast<FnRecalloc>(GetProcAddress(ucrt, "_recalloc"));
        g_origFree = reinterpret_cast<FnFree>(GetProcAddress(ucrt, "free"));
        g_origAlignedMalloc = reinterpret_cast<FnAlignedMalloc>(GetProcAddress(ucrt, "_aligned_malloc"));
        g_origAlignedRealloc = reinterpret_cast<FnAlignedRealloc>(GetProcAddress(ucrt, "_aligned_realloc"));
        g_origAlignedFree = reinterpret_cast<FnAlignedFree>(GetProcAddress(ucrt, "_aligned_free"));
    }
    if (HMODULE ucrtDbg = GetModuleHandleW(L"ucrtbased.dll")) {
        g_origDbgMalloc = reinterpret_cast<FnMalloc>(GetProcAddress(ucrtDbg, "malloc"));
        g_origDbgCalloc = reinterpret_cast<FnCalloc>(GetProcAddress(ucrtDbg, "calloc"));
        g_origDbgRealloc = reinterpret_cast<FnRealloc>(GetProcAddress(ucrtDbg, "realloc"));
        g_origDbgRecalloc = reinterpret_cast<FnRecalloc>(GetProcAddress(ucrtDbg, "_recalloc"));
        g_origDbgFree = reinterpret_cast<FnFree>(GetProcAddress(ucrtDbg, "free"));
        g_origDbgAlignedMalloc = reinterpret_cast<FnAlignedMalloc>(GetProcAddress(ucrtDbg, "_aligned_malloc"));
        g_origDbgAlignedRealloc = reinterpret_cast<FnAlignedRealloc>(GetProcAddress(ucrtDbg, "_aligned_realloc"));
        g_origDbgAlignedFree = reinterpret_cast<FnAlignedFree>(GetProcAddress(ucrtDbg, "_aligned_free"));
    }

    std::vector<HMODULE> mods(512);
    DWORD needed = 0;
    if (EnumProcessModulesEx(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed, LIST_MODULES_ALL)) {
        if (needed > mods.size() * sizeof(HMODULE)) {
            mods.resize(needed / sizeof(HMODULE) + 16);
            EnumProcessModulesEx(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed, LIST_MODULES_ALL);
        }
        const size_t count = (std::min<size_t>)(needed / sizeof(HMODULE), mods.size());
        for (size_t i = 0; i < count; ++i) {
            patchModuleIat(mods[i]);
        }
    }
    g_modCacheDirty.store(true, std::memory_order_release);
    g_sampleConfigEpoch.fetch_add(1, std::memory_order_relaxed);
    g_hooksActive.store(true, std::memory_order_release);

    // Watch dynamically loaded/unloaded plugins (LoadLibrary / FreeLibrary)
    if (HMODULE nt = GetModuleHandleW(L"ntdll.dll")) {
        auto pReg = reinterpret_cast<FnLdrRegisterDllNotification>(GetProcAddress(nt, "LdrRegisterDllNotification"));
        if (pReg && !g_dllNotifyCookie) {
            pReg(0, &onDllNotification, nullptr, &g_dllNotifyCookie);
        }
    }
}

// Quiescent Detach: restores IAT slots First, stops accounting, drains microsecond table pins,
// and releases all tracking memory WITHOUT calling FreeLibraryAndExitThread (100% eliminates self-unload crashes!).
void quiescentDetachAndClear(bool releaseMemoryTables)
{
    ScopedInHookFlag guard;

    if (g_dllNotifyCookie) {
        if (HMODULE nt = GetModuleHandleW(L"ntdll.dll")) {
            auto pUnreg = reinterpret_cast<FnLdrUnregisterDllNotification>(GetProcAddress(nt, "LdrUnregisterDllNotification"));
            if (pUnreg) pUnreg(g_dllNotifyCookie);
        }
        g_dllNotifyCookie = nullptr;
    }

    // 1. Restore IAT slots BEFORE turning off g_hooksActive, using CAS so third-party hooks installed later aren't clobbered
    AcquireSRWLockExclusive(&g_patchLock);
    for (auto it = g_patchedSlots.rbegin(); it != g_patchedSlots.rend(); ++it) {
        if (!it->iatEntry || !it->originalFn) continue;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(it->iatEntry, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) continue;
        DWORD oldProt = 0;
        if (VirtualProtect(it->iatEntry, sizeof(void *), PAGE_READWRITE, &oldProt)) {
            if (it->hookFn) {
                InterlockedCompareExchangePointer(it->iatEntry, it->originalFn, it->hookFn);
            } else {
                InterlockedExchangePointer(it->iatEntry, it->originalFn);
            }
            DWORD dummy = 0;
            VirtualProtect(it->iatEntry, sizeof(void *), oldProt, &dummy);
        }
    }
    g_patchedSlots.clear();
    ReleaseSRWLockExclusive(&g_patchLock);

    // 2. Disable hook accounting and wait for in-flight microsecond table updates to drain
    g_hooksActive.store(false, std::memory_order_release);
    for (int i = 0; i < 500 && g_inAccounting.load(std::memory_order_acquire) > 0; ++i) {
        Sleep(2);
    }

    if (!releaseMemoryTables || g_inAccounting.load(std::memory_order_acquire) > 0) {
        return;
    }

    // 3. Reclaim all internal tracking memory so target process has zero residual heap footprint
    for (auto &shard : g_shards) {
        AcquireSRWLockExclusive(&shard.lock);
        std::unordered_map<uintptr_t, LiveAlloc>().swap(shard.map);
        ReleaseSRWLockExclusive(&shard.lock);
    }
    AcquireSRWLockExclusive(&g_stackLock);
    std::unordered_map<StackKey, uint32_t, StackKeyHash>().swap(g_stackIds);
    std::deque<StackAgg>().swap(g_stacks);
    ReleaseSRWLockExclusive(&g_stackLock);

    AcquireSRWLockExclusive(&g_modCacheLock);
    std::vector<RrsAgent::ModuleInfo>().swap(g_cachedModules);
    g_modCacheDirty.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_modCacheLock);

    g_totalAllocEvents.store(0, std::memory_order_relaxed);
    g_totalFreeEvents.store(0, std::memory_order_relaxed);
}

void setBaselineSnapshot()
{
    ScopedInHookFlag guard;
    AcquireSRWLockExclusive(&g_stackLock);
    for (auto &agg : g_stacks) {
        agg.baseBytes = (std::max<int64_t>)(0, agg.liveBytes.load(std::memory_order_relaxed));
        agg.baseCount = (std::max<int64_t>)(0, agg.liveCount.load(std::memory_order_relaxed));
    }
    ReleaseSRWLockExclusive(&g_stackLock);
}

std::vector<RrsAgent::ModuleInfo> getCachedOrRefreshModules()
{
    ScopedInHookFlag guard;
    if (g_modCacheDirty.exchange(false, std::memory_order_acq_rel)) {
        auto fresh = RrsAgent::enumerateProcessModules(GetCurrentProcess(), true);
        AcquireSRWLockExclusive(&g_modCacheLock);
        g_cachedModules = std::move(fresh);
        auto copy = g_cachedModules;
        ReleaseSRWLockExclusive(&g_modCacheLock);
        return copy;
    }
    AcquireSRWLockShared(&g_modCacheLock);
    const bool empty = g_cachedModules.empty();
    auto copy = g_cachedModules;
    ReleaseSRWLockShared(&g_modCacheLock);
    if (empty) {
        auto fresh = RrsAgent::enumerateProcessModules(GetCurrentProcess(), true);
        AcquireSRWLockExclusive(&g_modCacheLock);
        g_cachedModules = fresh;
        ReleaseSRWLockExclusive(&g_modCacheLock);
        return fresh;
    }
    return copy;
}

std::string buildSnapshotJson()
{
    ScopedInHookFlag guard; // RAII preserves caller's g_inHook state!
    const auto mods = getCachedOrRefreshModules();

    std::vector<StackSnap> snap;
    int64_t totalLiveBytes = 0;
    int64_t totalLiveCount = 0;
    int64_t totalDeltaBytes = 0;
    int64_t totalDeltaCount = 0;

    AcquireSRWLockShared(&g_stackLock);
    snap.reserve(g_stacks.size());
    for (const auto &agg : g_stacks) {
        const int64_t lBytes = (std::max<int64_t>)(0, agg.liveBytes.load(std::memory_order_relaxed));
        const int64_t lCount = (std::max<int64_t>)(0, agg.liveCount.load(std::memory_order_relaxed));
        const int64_t dBytes = lBytes - agg.baseBytes;
        const int64_t dCount = lCount - agg.baseCount;
        totalLiveBytes += lBytes;
        totalLiveCount += lCount;
        totalDeltaBytes += dBytes;
        totalDeltaCount += dCount;
        if (dBytes > 0 || lBytes > 0) {
            snap.push_back({agg.key, lBytes, lCount, agg.baseBytes, agg.baseCount, agg.oldestTickMs});
        }
    }
    ReleaseSRWLockShared(&g_stackLock);

    std::sort(snap.begin(), snap.end(), [](const StackSnap &a, const StackSnap &b) {
        const int64_t da = a.liveBytes - a.baseBytes;
        const int64_t db = b.liveBytes - b.baseBytes;
        if (da != db) return da > db;
        return a.liveBytes > b.liveBytes;
    });
    if (snap.size() > 80) snap.resize(80);

    const uint64_t nowMs = GetTickCount64();
    std::string js;
    js.reserve(32768);
    js += "{\"engine\":\"Hook\",\"pid\":";
    js += std::to_string(GetCurrentProcessId());
    js += ",\"time\":\"";
    js += RrsAgent::formatLocalNow();
    js += "\",\"sample_bytes\":";
    js += std::to_string(g_sampleIntervalBytes.load(std::memory_order_relaxed));
    js += ",\"total_alloc_events\":";
    js += std::to_string(g_totalAllocEvents.load(std::memory_order_relaxed));
    js += ",\"total_free_events\":";
    js += std::to_string(g_totalFreeEvents.load(std::memory_order_relaxed));
    js += ",\"lost_events\":0,\"total_live_bytes\":";
    js += std::to_string(totalLiveBytes);
    js += ",\"total_live_count\":";
    js += std::to_string(totalLiveCount);
    js += ",\"total_delta_bytes\":";
    js += std::to_string(totalDeltaBytes);
    js += ",\"total_delta_count\":";
    js += std::to_string(totalDeltaCount);

    js += ",\"modules\":[";
    for (size_t i = 0; i < mods.size(); ++i) {
        if (i) js.push_back(',');
        js += "{\"name\":\""; js += RrsAgent::jsonEscape(mods[i].name);
        js += "\",\"path\":\""; js += RrsAgent::jsonEscape(mods[i].fullPath);
        js += "\",\"base\":"; js += std::to_string(mods[i].baseAddress);
        js += ",\"size\":"; js += std::to_string(mods[i].size);
        js += ",\"pdb\":\""; js += RrsAgent::jsonEscape(mods[i].pdbName);
        js += "\",\"guid_age\":\""; js += RrsAgent::jsonEscape(mods[i].guidAge);
        js += "\",\"file_version\":\""; js += RrsAgent::jsonEscape(mods[i].fileVersion);
        js += "\",\"pe_timestamp\":\""; js += RrsAgent::jsonEscape(mods[i].peTimestamp);
        js += "\",\"file_mtime\":\""; js += RrsAgent::jsonEscape(mods[i].fileMtime);
        js += "\",\"file_size\":"; js += std::to_string(mods[i].fileSize);
        js += "}";
    }
    js += "],\"stacks\":[";
    for (size_t i = 0; i < snap.size(); ++i) {
        const auto &s = snap[i];
        const int64_t dBytes = s.liveBytes - s.baseBytes;
        const int64_t dCount = s.liveCount - s.baseCount;
        const double ageSec = (nowMs >= s.oldestTickMs) ? static_cast<double>(nowMs - s.oldestTickMs) / 1000.0 : 0.0;
        if (i) js.push_back(',');
        js += "{\"kind\":\""; js += kindName(s.key.kind);
        js += "\",\"live_bytes\":"; js += std::to_string(s.liveBytes);
        js += ",\"live_count\":"; js += std::to_string(s.liveCount);
        js += ",\"delta_bytes\":"; js += std::to_string(dBytes);
        js += ",\"delta_count\":"; js += std::to_string(dCount);
        js += ",\"age_sec\":"; js += std::to_string(static_cast<int64_t>(ageSec));
        js += ",\"frames\":[";
        // Emit frames in Leaf -> Root order (RtlCaptureStackBackTrace already captures Leaf -> Root!)
        for (uint8_t f = 0; f < s.key.depth; ++f) {
            if (f) js.push_back(',');
            uint64_t rva = 0;
            const int mi = RrsAgent::findModuleForAddress(mods, static_cast<uint64_t>(s.key.frames[f]), &rva);
            js += "[";
            js += std::to_string(mi);
            js += ",";
            js += std::to_string(mi >= 0 ? rva : static_cast<uint64_t>(s.key.frames[f]));
            js += "]";
        }
        js += "]}";
    }
    js += "]}\n";
    return js;
}

// Build restricted pipe DACL: SYSTEM + Administrators + current process owner SID (no Everyone/NULL DACL)
PSECURITY_DESCRIPTOR buildOwnerAndAdminPipeSd()
{
    std::wstring sddl = L"D:(A;;GA;;;SY)(A;;GA;;;BA)";
    HANDLE hTok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok)) {
        DWORD need = 0;
        GetTokenInformation(hTok, TokenUser, nullptr, 0, &need);
        if (need > 0) {
            std::vector<uint8_t> buf(need);
            if (GetTokenInformation(hTok, TokenUser, buf.data(), need, &need)) {
                auto *tu = reinterpret_cast<TOKEN_USER *>(buf.data());
                LPWSTR sidStr = nullptr;
                if (tu->User.Sid && ConvertSidToStringSidW(tu->User.Sid, &sidStr) && sidStr) {
                    sddl += L"(A;;GA;;;";
                    sddl += sidStr;
                    sddl += L")";
                    LocalFree(sidStr);
                }
            }
        }
        CloseHandle(hTok);
    }
    PSECURITY_DESCRIPTOR pSd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &pSd, nullptr)) {
        return pSd;
    }
    return nullptr;
}

bool overlappedIoWithTimeout(HANDLE hPipe, HANDLE hEvent, bool isWrite, void *buf, DWORD len, DWORD timeoutMs, DWORD *outBytes)
{
    if (outBytes) *outBytes = 0;
    ResetEvent(hEvent);
    OVERLAPPED ov{};
    ov.hEvent = hEvent;
    DWORD done = 0;
    const BOOL ok = isWrite
        ? WriteFile(hPipe, buf, len, &done, &ov)
        : ReadFile(hPipe, buf, len, &done, &ov);
    if (ok) {
        if (outBytes) *outBytes = done;
        return true;
    }
    if (GetLastError() != ERROR_IO_PENDING) return false;
    const DWORD w = WaitForSingleObject(hEvent, timeoutMs);
    if (w != WAIT_OBJECT_0) {
        CancelIoEx(hPipe, &ov);
        GetOverlappedResult(hPipe, &ov, &done, TRUE); // Must drain OVERLAPPED before stack frame returns!
        return false;
    }
    if (!GetOverlappedResult(hPipe, &ov, &done, FALSE)) return false;
    if (outBytes) *outBytes = done;
    return true;
}

DWORD WINAPI pipeServerThread(LPVOID)
{
    g_inHook = true;
    g_lastClientTickMs.store(GetTickCount64(), std::memory_order_relaxed);
    installAllIatHooks();

    wchar_t pipeName[128];
    std::swprintf(pipeName, std::size(pipeName), L"\\\\.\\pipe\\RrsMemHook_%lu", GetCurrentProcessId());

    PSECURITY_DESCRIPTOR pPipeSd = buildOwnerAndAdminPipeSd();
    SECURITY_DESCRIPTOR fallbackSd{};
    InitializeSecurityDescriptor(&fallbackSd, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&fallbackSd, TRUE, nullptr, FALSE);
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), pPipeSd ? pPipeSd : &fallbackSd, FALSE};

    HANDLE hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    while (!g_detaching.load(std::memory_order_acquire)) {
        HANDLE hPipe = CreateNamedPipeW(
            pipeName,
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            2, 262144, 16384, 2000, &sa);
        if (hPipe == INVALID_HANDLE_VALUE) {
            Sleep(200);
            continue;
        }

        bool connected = false;
        ResetEvent(hEvent);
        OVERLAPPED ov{};
        ov.hEvent = hEvent;
        if (ConnectNamedPipe(hPipe, &ov)) {
            connected = true;
        } else {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING) {
                while (!g_detaching.load(std::memory_order_acquire)) {
                    const DWORD w = WaitForSingleObject(hEvent, 2000);
                    if (w == WAIT_OBJECT_0) {
                        DWORD dummy = 0;
                        connected = (GetOverlappedResult(hPipe, &ov, &dummy, FALSE) != FALSE);
                        break;
                    }
                    // Orphan Watchdog: if RrsMemAgent crashed/disappeared for >10m, auto-unhook & free tables
                    if (g_hooksActive.load(std::memory_order_acquire)) {
                        const uint64_t nowMs = GetTickCount64();
                        const uint64_t lastMs = g_lastClientTickMs.load(std::memory_order_relaxed);
                        if (nowMs > lastMs && (nowMs - lastMs) > kIdleWatchdogTimeoutMs) {
                            quiescentDetachAndClear(true);
                        }
                    }
                }
                if (!connected) {
                    CancelIoEx(hPipe, &ov);
                    DWORD dummy = 0;
                    GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                }
            }
        }

        if (connected && !g_detaching.load(std::memory_order_acquire)) {
            g_lastClientTickMs.store(GetTickCount64(), std::memory_order_relaxed);
            char cmdBuf[512]{};
            DWORD bytesRead = 0;
            if (overlappedIoWithTimeout(hPipe, hEvent, false, cmdBuf, sizeof(cmdBuf) - 1, 3000, &bytesRead)
                && bytesRead > 0) {
                std::string cmd(cmdBuf, bytesRead);
                while (!cmd.empty() && (cmd.back() == '\r' || cmd.back() == '\n' || cmd.back() == ' ')) cmd.pop_back();
                std::string resp = "{\"ok\":true}\n";
                if (cmd == "PING") {
                    resp = g_hooksActive.load(std::memory_order_acquire)
                        ? "{\"ok\":true,\"engine\":\"Hook\",\"active\":true}\n"
                        : "{\"ok\":true,\"engine\":\"Hook\",\"active\":false}\n";
                } else if (cmd == "SNAPSHOT") {
                    if (!g_hooksActive.load(std::memory_order_acquire)) installAllIatHooks();
                    resp = buildSnapshotJson();
                } else if (cmd == "BASELINE") {
                    setBaselineSnapshot();
                    resp = "{\"ok\":true,\"action\":\"baseline\"}\n";
                } else if (cmd.rfind("CONFIG ", 0) == 0 || cmd.rfind("ATTACH ", 0) == 0) {
                    const uint64_t sb = std::strtoull(cmd.c_str() + 7, nullptr, 10);
                    g_sampleIntervalBytes.store(sb, std::memory_order_relaxed);
                    g_sampleConfigEpoch.fetch_add(1, std::memory_order_relaxed);
                    if (!g_hooksActive.load(std::memory_order_acquire)) {
                        installAllIatHooks();
                    }
                    resp = "{\"ok\":true,\"sample_bytes\":" + std::to_string(sb) + "}\n";
                } else if (cmd == "DETACH") {
                    quiescentDetachAndClear(true);
                    resp = "{\"ok\":true,\"action\":\"detach\"}\n";
                }
                DWORD written = 0;
                if (overlappedIoWithTimeout(hPipe, hEvent, true, const_cast<char *>(resp.data()),
                                            static_cast<DWORD>(resp.size()), 5000, &written)
                    && written == resp.size()) {
                    FlushFileBuffers(hPipe); // Ensure client drains full response (>8KB) before DisconnectNamedPipe!
                }
            }
            DisconnectNamedPipe(hPipe);
        }
        CloseHandle(hPipe);
    }

    if (hEvent) CloseHandle(hEvent);
    if (pPipeSd) LocalFree(pPipeSd);
    quiescentDetachAndClear(false);
    return 0;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReason, LPVOID lpvReserved)
{
    if (ulReason == DLL_PROCESS_ATTACH) {
        g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        HANDLE hTh = CreateThread(nullptr, 0, pipeServerThread, nullptr, 0, nullptr);
        if (hTh) CloseHandle(hTh); // Avoid thread handle leak
    } else if (ulReason == DLL_PROCESS_DETACH) {
        g_detaching.store(true, std::memory_order_release);
        g_hooksActive.store(false, std::memory_order_release);
        // If lpvReserved != nullptr, the entire process is terminating: OS reclaims address space directly;
        // NEVER acquire locks, call LdrUnregisterDllNotification, or Sleep under Loader Lock!
        if (lpvReserved == nullptr) {
            quiescentDetachAndClear(false);
        }
    }
    return TRUE;
}
