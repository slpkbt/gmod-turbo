#include "config.h"

#include <atomic>
#include <cstring>
#include <algorithm>

// ---------------------------------------------------------------------------
// GModTurbo v6.0: MemTurbo v2 — Thread-Local Slab Allocator (<= 8192B)
// Hooks tier0.dll g_pMemAlloc (IMemAlloc) for allocations <= 8192 bytes:
//   - Dedicated 512 MB virtual reserve (lazy 64KB commit -> 0 RAM until used!)
//   - Covers CUtlMemory, KeyValues, Matrix3x4[128] bone arrays (6144B), VGUI & net bufs!
//   - Bit-scan SizeToClass (__builtin_clzll) + per-class TLS watermarks.
//   - Any pre-existing or >8192B pointer routes 100% safely to original tier0.
// ---------------------------------------------------------------------------

namespace {

static constexpr size_t   kSlabSize      = 65536;             // 64 KB per slab page
static constexpr size_t   kMaxPages      = 8192;              // 8192 * 64 KB = 512 MB virtual reserve
static constexpr size_t   kArenaBytes    = kSlabSize * kMaxPages;
static constexpr int      kNumClasses    = 10;
static constexpr size_t   kClassSizes[kNumClasses]   = { 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192 };
static constexpr uint32_t kTlsMaxCached[kNumClasses] = { 128, 128, 128, 128, 128, 128, 48, 32, 16, 12 };
static constexpr uint32_t kTlsBatchCnt[kNumClasses]  = { 32,  32,  32,  32,  32,  32,  12,  8,  4,  4 };

struct SlabNode {
    SlabNode* next;
};

struct SpinLock {
    std::atomic_flag flag = ATOMIC_FLAG_INIT;
    inline void Lock() {
        while (flag.test_and_set(std::memory_order_acquire)) {
            while (flag.test(std::memory_order_relaxed)) YieldProcessor();
        }
    }
    inline void Unlock() {
        flag.clear(std::memory_order_release);
    }
};

struct alignas(64) ClassPool {
    SpinLock  lock;
    SlabNode* head = nullptr;
    uint32_t  count = 0;
};

static uintptr_t               g_arenaBase = 0;
static uintptr_t               g_arenaEnd  = 0;
static std::atomic<uint32_t>   g_nextPage{0};
static uint8_t                 g_pageClass[kMaxPages];
static ClassPool               g_pools[kNumClasses];
static std::atomic<bool>       g_memActive{false};
static std::atomic<bool>       g_memHooked{false};

// IMemAlloc original vtable pointers (verified on GMod x64 tier0.dll)
using FnMemAlloc   = void*  (*)(void* self, size_t nSize);
using FnMemRealloc = void*  (*)(void* self, void* pMem, size_t nSize);
using FnMemFree    = void   (*)(void* self, void* pMem);
using FnMemGetSize = size_t (*)(void* self, void* pMem);

static FnMemAlloc   g_origAlloc   = nullptr;
static FnMemRealloc g_origRealloc = nullptr;
static FnMemFree    g_origFree    = nullptr;
static FnMemGetSize g_origGetSize = nullptr;

static inline int SizeToClass(size_t sz) {
    if (sz <= 16)   return 0;
    if (sz > 8192)  return -1;
    // Branchless power-of-2 class index: 17..32 -> 1, 33..64 -> 2, ..., 4097..8192 -> 9
    return 60 - __builtin_clzll(static_cast<unsigned long long>(sz - 1));
}

static inline bool IsArenaPtr(const void* p) {
    uintptr_t a = reinterpret_cast<uintptr_t>(p);
    return a >= g_arenaBase && a < g_arenaEnd;
}

static bool CommitNewSlab(int cls) {
    uint32_t pageIdx = g_nextPage.load(std::memory_order_relaxed);
    do {
        if (pageIdx >= kMaxPages) return false;
    } while (!g_nextPage.compare_exchange_weak(pageIdx, pageIdx + 1, std::memory_order_relaxed));

    uintptr_t pageAddr = g_arenaBase + size_t(pageIdx) * kSlabSize;
    void* committed = VirtualAlloc(reinterpret_cast<void*>(pageAddr), kSlabSize, MEM_COMMIT, PAGE_READWRITE);
    if (!committed) return false;

    g_pageClass[pageIdx] = static_cast<uint8_t>(cls);

    const size_t blockSz = kClassSizes[cls];
    const size_t nBlocks = kSlabSize / blockSz;
    auto* raw = static_cast<uint8_t*>(committed);

    SlabNode* first = reinterpret_cast<SlabNode*>(raw);
    SlabNode* cur   = first;
    for (size_t i = 1; i < nBlocks; ++i) {
        SlabNode* nxt = reinterpret_cast<SlabNode*>(raw + i * blockSz);
        cur->next = nxt;
        cur = nxt;
    }

    ClassPool& pool = g_pools[cls];
    pool.lock.Lock();
    cur->next = pool.head;
    pool.head = first;
    pool.count += static_cast<uint32_t>(nBlocks);
    pool.lock.Unlock();
    return true;
}

struct TlsSlabCache {
    SlabNode* head[kNumClasses]  = {};
    uint32_t  count[kNumClasses] = {};
    uint32_t  statBatch          = 0;

    ~TlsSlabCache() {
        if (statBatch > 0) {
            g_stats.slab_alloc_hits.fetch_add(statBatch, std::memory_order_relaxed);
            statBatch = 0;
        }
        if (!g_memActive.load(std::memory_order_acquire)) return;
        for (int cls = 0; cls < kNumClasses; ++cls) {
            if (!head[cls]) continue;
            SlabNode* tail = head[cls];
            while (tail->next) tail = tail->next;
            ClassPool& pool = g_pools[cls];
            pool.lock.Lock();
            tail->next = pool.head;
            pool.head  = head[cls];
            pool.count += count[cls];
            pool.lock.Unlock();
            head[cls]  = nullptr;
            count[cls] = 0;
        }
    }
};

static thread_local TlsSlabCache t_cache;

static void* SlabAllocFast(int cls) {
    SlabNode* n = t_cache.head[cls];
    if (n) {
        t_cache.head[cls] = n->next;
        --t_cache.count[cls];
        return n;
    }

    // Refill a batch from global pool (or commit a new 64KB slab if empty)
    ClassPool& pool = g_pools[cls];
    for (int attempt = 0; attempt < 2; ++attempt) {
        pool.lock.Lock();
        if (pool.head) {
            SlabNode* batchHead = pool.head;
            SlabNode* batchTail = batchHead;
            uint32_t taken = 1;
            const uint32_t batchGoal = kTlsBatchCnt[cls];
            while (taken < batchGoal && batchTail->next) {
                batchTail = batchTail->next;
                ++taken;
            }
            pool.head  = batchTail->next;
            pool.count = (pool.count >= taken) ? (pool.count - taken) : 0;
            pool.lock.Unlock();

            batchTail->next   = nullptr;
            t_cache.head[cls] = batchHead->next;
            t_cache.count[cls]= taken - 1;
            return batchHead;
        }
        pool.lock.Unlock();

        if (attempt != 0 || !CommitNewSlab(cls)) break;
    }
    return nullptr;
}

static void SlabFreeFast(void* p, int cls) {
    auto* n = static_cast<SlabNode*>(p);
    n->next = t_cache.head[cls];
    t_cache.head[cls] = n;
    ++t_cache.count[cls];

    // Flush half back to global pool if TLS cache grows past class watermark
    const uint32_t maxCached = kTlsMaxCached[cls];
    if (t_cache.count[cls] >= maxCached) {
        const uint32_t flushCount = maxCached / 2;
        SlabNode* flushHead = t_cache.head[cls];
        SlabNode* flushTail = flushHead;
        for (uint32_t i = 1; i < flushCount && flushTail->next; ++i) {
            flushTail = flushTail->next;
        }
        t_cache.head[cls] = flushTail->next;
        t_cache.count[cls] -= flushCount;

        ClassPool& pool = g_pools[cls];
        pool.lock.Lock();
        flushTail->next = pool.head;
        pool.head = flushHead;
        pool.count += flushCount;
        pool.lock.Unlock();
    }
}

// ---------------------------------------------------------------------------
// IMemAlloc VTable Hooks
// ---------------------------------------------------------------------------
static void* Hook_MemAlloc(void* self, size_t nSize) {
    if (g_memActive.load(std::memory_order_acquire)) {
        int cls = SizeToClass(nSize ? nSize : 1);
        if (cls >= 0) {
            void* p = SlabAllocFast(cls);
            if (p) {
                if ((++t_cache.statBatch & 255u) == 0) {
                    g_stats.slab_alloc_hits.fetch_add(256, std::memory_order_relaxed);
                    t_cache.statBatch = 0;
                }
                return p;
            }
        }
    }
    return g_origAlloc(self, nSize);
}

static void Hook_MemFree(void* self, void* pMem) {
    if (!pMem) return;
    if (IsArenaPtr(pMem)) {
        size_t pageIdx = (reinterpret_cast<uintptr_t>(pMem) - g_arenaBase) >> 16;
        SlabFreeFast(pMem, g_pageClass[pageIdx]);
        return;
    }
    g_origFree(self, pMem);
}

static void* Hook_MemRealloc(void* self, void* pMem, size_t nSize) {
    if (!pMem) return Hook_MemAlloc(self, nSize);
    if (nSize == 0) {
        Hook_MemFree(self, pMem);
        return nullptr;
    }
    if (IsArenaPtr(pMem)) {
        size_t pageIdx = (reinterpret_cast<uintptr_t>(pMem) - g_arenaBase) >> 16;
        size_t oldSz   = kClassSizes[g_pageClass[pageIdx]];
        if (nSize <= oldSz && nSize > (oldSz >> 2)) {
            return pMem; // Zero-copy in-place reuse!
        }
        void* newPtr = Hook_MemAlloc(self, nSize);
        if (!newPtr) return nullptr;
        std::memcpy(newPtr, pMem, std::min(oldSz, nSize));
        SlabFreeFast(pMem, g_pageClass[pageIdx]);
        return newPtr;
    }
    return g_origRealloc(self, pMem, nSize);
}

static size_t Hook_MemGetSize(void* self, void* pMem) {
    if (!pMem) return 0;
    if (IsArenaPtr(pMem)) {
        size_t pageIdx = (reinterpret_cast<uintptr_t>(pMem) - g_arenaBase) >> 16;
        return kClassSizes[g_pageClass[pageIdx]];
    }
    return g_origGetSize(self, pMem);
}

} // namespace

void MemTurbo_Init() {
    if (!g_cfg.enable_slab_allocator || g_memHooked.exchange(true)) return;

    HMODULE hTier0 = GetModuleHandleA("tier0.dll");
    if (!hTier0) {
        g_memHooked.store(false);
        return;
    }

    auto** ppMemAlloc = reinterpret_cast<void**>(GetProcAddress(hTier0, "g_pMemAlloc"));
    if (!ppMemAlloc || !*ppMemAlloc) {
        TurboLog("MemTurbo: g_pMemAlloc not ready in tier0.dll.");
        g_memHooked.store(false);
        return;
    }

    void* memAlloc = *ppMemAlloc;
    void** vt = *reinterpret_cast<void***>(memAlloc);
    if (!vt) return;

    // Reserve dedicated 512 MB address range (zero physical RAM used until pages commit lazily)
    void* arena = VirtualAlloc(nullptr, kArenaBytes, MEM_RESERVE, PAGE_NOACCESS);
    if (!arena) {
        TurboLog("MemTurbo: VirtualAlloc(MEM_RESERVE 512MB) failed (err=%lu).", GetLastError());
        return;
    }
    g_arenaBase = reinterpret_cast<uintptr_t>(arena);
    g_arenaEnd  = g_arenaBase + kArenaBytes;

    // Patch IMemAlloc vtable slots [0,1]=Alloc, [2,3]=Realloc, [4,5]=Free, [8]=GetSize
    DWORD oldProt = 0;
    if (!VirtualProtect(&vt[0], sizeof(void*) * 9, PAGE_EXECUTE_READWRITE, &oldProt)) {
        VirtualFree(arena, 0, MEM_RELEASE);
        g_arenaBase = g_arenaEnd = 0;
        return;
    }

    g_origAlloc   = reinterpret_cast<FnMemAlloc>(vt[0]);
    g_origRealloc = reinterpret_cast<FnMemRealloc>(vt[2]);
    g_origFree    = reinterpret_cast<FnMemFree>(vt[4]);
    g_origGetSize = reinterpret_cast<FnMemGetSize>(vt[8]);

    // The first slab block must never reach the previous Free or GetSize.
    // Use atomic pointer publication even if tier0 allocates on another thread.
    InterlockedExchangePointer(&vt[8], reinterpret_cast<void*>(&Hook_MemGetSize));
    InterlockedExchangePointer(&vt[4], reinterpret_cast<void*>(&Hook_MemFree));
    InterlockedExchangePointer(&vt[5], reinterpret_cast<void*>(&Hook_MemFree));
    InterlockedExchangePointer(&vt[2], reinterpret_cast<void*>(&Hook_MemRealloc));
    InterlockedExchangePointer(&vt[3], reinterpret_cast<void*>(&Hook_MemRealloc));
    InterlockedExchangePointer(&vt[0], reinterpret_cast<void*>(&Hook_MemAlloc));
    InterlockedExchangePointer(&vt[1], reinterpret_cast<void*>(&Hook_MemAlloc));
    g_memActive.store(true, std::memory_order_release);

    VirtualProtect(&vt[0], sizeof(void*) * 9, oldProt, &oldProt);
    TurboLog("MemTurbo v2: Hooked tier0.dll g_pMemAlloc (%p) with 512MB TLS slab allocator (<=8192B, 10 size classes).", memAlloc);
}

void MemTurbo_Shutdown() {
    // Stop routing new allocations to slab on process teardown, but NEVER VirtualFree the arena
    // because tier0/engine/vstdlib static destructors may still free arena pointers after d3d9 detaches.
    g_memActive.store(false, std::memory_order_release);
}
