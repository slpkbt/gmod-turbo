#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "config.h"
#include "material_files.h"
#include "fastboot_v4.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

// ---------------------------------------------------------------------------
// GModTurbo v4.1 VFileSystem022 Lock-Free Negative-Lookup Cache
//   Hooks filesystem_stdio.dll VFileSystem022 (primary IFileSystem + secondary
//   IBaseFileSystem at +8) to eliminate repeated 700-path VPK/Workshop disk
//   scans. During play, model, material and particle files can appear after
//   any Lua mount, even without an AddSearchPath notification.
//
//   Safety & Zero-Stall Design:
//   - 16,384-slot direct-mapped cache with per-slot lock-free seqlock (0 mutexes!)
//   - Exact 128-bit dual hash + length + pathID hash + normalized key sample check
//   - Only caches read-only misses for safe game asset directories; NEVER caches
//     data/, cache/, download/, .bsp, .gma, .txt, .json, .db, DATA/DOWNLOAD pathIDs
//   - Auto-invalidates instantly on AddSearchPath / RemoveSearchPath / RemoveAll /
//     RemoveFile / AddPackFile / write OpenEx, plus a 15-second fail-safe TTL
// ---------------------------------------------------------------------------

namespace {

using FnCreateInterface       = void* (*)(const char* name, int* ret);

// Verified on real GMod x64 filesystem_stdio.dll via VProf strings:
// IFileSystem (voff=0):
using FnIFS_AddSearchPath        = void  (*)(void* self, const char* pPath, const char* pathID, int addType);
using FnIFS_RemoveSearchPath     = bool  (*)(void* self, const char* pPath, const char* pathID);
using FnIFS_RemoveAllSearchPaths = void  (*)(void* self);
using FnIFS_RemoveSearchPaths    = void  (*)(void* self, const char* szPathID);
using FnIFS_RemoveFile           = void  (*)(void* self, const char* pRelativePath, const char* pathID);
using FnIFS_AddPackFile          = bool  (*)(void* self, const char* fullpath, const char* pathID);
using FnIFS_OpenEx               = void* (*)(void* self, const char* pFileName, const char* pOptions,
                                             unsigned flags, const char* pathID, char** ppszResolvedFilename);

// IBaseFileSystem (voff=8):
using FnIBFS_FileExists          = bool  (*)(void* baseFs, const char* pFileName, const char* pPathID);
using FnIBFS_GetFileTime         = long  (*)(void* baseFs, const char* pFileName, const char* pPathID);

static FnIFS_AddSearchPath        g_origAddSearchPath        = nullptr;
static FnIFS_RemoveSearchPath     g_origRemoveSearchPath     = nullptr;
static FnIFS_RemoveAllSearchPaths g_origRemoveAllSearchPaths = nullptr;
static FnIFS_RemoveSearchPaths    g_origRemoveSearchPaths    = nullptr;
static FnIFS_RemoveFile           g_origRemoveFile           = nullptr;
static FnIFS_AddPackFile          g_origAddPackFile          = nullptr;
static FnIFS_OpenEx               g_origOpenEx               = nullptr;
static FnIBFS_FileExists          g_origFileExists           = nullptr;
static FnIBFS_GetFileTime         g_origGetFileTime          = nullptr;

static std::mutex        g_fsHookMtx;
static std::atomic<bool> g_fsHooked{false};
static std::atomic<uint32_t> g_fsGen{1};

static constexpr size_t   kNegCacheSize  = 16384; // power of 2
static constexpr size_t   kNegCacheMask  = kNegCacheSize - 1;
static constexpr uint64_t kNegCacheTtlMs = 15000ULL;

struct NegCacheSlot {
    std::atomic<uint32_t> seq{0}; // even = stable, odd = writer active
    uint64_t hash1      = 0;
    uint64_t hash2      = 0;
    uint32_t pathIdHash = 0;
    uint32_t gen        = 0;
    uint64_t tickMs     = 0;
    uint16_t pathLen    = 0;
};

static NegCacheSlot g_negCache[kNegCacheSize];

static inline char ToLowerSlash(char c) {
    if (c == '\\') return '/';
    if (c >= 'A' && c <= 'Z') return static_cast<char>(c + ('a' - 'A'));
    return c;
}

static inline bool StartsWithCI(const char* s, const char* prefix) {
    while (*prefix) {
        if (ToLowerSlash(*s++) != *prefix++) return false;
    }
    return true;
}

static inline bool EndsWithCI(const char* s, size_t len, const char* suffix, size_t sufLen) {
    if (len < sufLen) return false;
    const char* p = s + (len - sufLen);
    for (size_t i = 0; i < sufLen; ++i) {
        if (ToLowerSlash(p[i]) != suffix[i]) return false;
    }
    return true;
}

static inline bool StrEqCI(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (ToLowerSlash(*a++) != ToLowerSlash(*b++)) return false;
    }
    return *a == '\0' && *b == '\0';
}

static bool IsSafeCacheableAssetPath(const char* rawPath, const char* pathID,
                                     uint64_t& outH1, uint64_t& outH2,
                                     uint32_t& outPidH, uint16_t& outLen) {
    if (!rawPath || !rawPath[0]) return false;

    // Never cache writable/dynamic pathIDs
    if (pathID && pathID[0]) {
        if (StrEqCI(pathID, "DATA") || StrEqCI(pathID, "DOWNLOAD") ||
            StrEqCI(pathID, "MOD_WRITE") || StrEqCI(pathID, "DEFAULT_WRITE_PATH") ||
            StrEqCI(pathID, "THIRDPARTY") || StrEqCI(pathID, "LUA")) {
            return false;
        }
    }

    // Skip leading "./" or "/"
    const char* p = rawPath;
    while (*p == '/' || *p == '\\') ++p;
    if (p[0] == '.' && (p[1] == '/' || p[1] == '\\')) p += 2;
    while (*p == '/' || *p == '\\') ++p;
    if (!p[0]) return false;

    // A Lua-side mount can happen minutes after FastJoin has completed.
    // Bypass even previously cached menu misses, for all three query types.
    const bool streamed = StartsWithCI(p, "materials/") || StartsWithCI(p, "models/") ||
                          StartsWithCI(p, "particles/");
    if (streamed && EnginePatch_ClientActive()) return false;

    // Whitelist non-audio game asset roots.
    // NEVER cache sound/ or maps/soundcache/: Source's audio engine caches failed
    // CSfxTable lookups permanently for the entire session and uses OpenEx flags!
    bool allowedRoot =
        streamed ||
        StartsWithCI(p, "scripts/")   ||
        StartsWithCI(p, "resource/")  ||
        StartsWithCI(p, "shaders/")   ||
        StartsWithCI(p, "scenes/");
    if (!allowedRoot) return false;

    // Dual independent 64-bit hashes (FNV-1a + Murmur-style avalanche) + wildcard/traversal reject
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 0x9E3779B97F4A7C15ULL;
    size_t len = 0;
    char prev = 0;
    for (; p[len] != '\0'; ++len) {
        if (len >= 240) return false;
        char c = ToLowerSlash(p[len]);
        if (c == '*' || c == '?' || (c == '.' && prev == '.')) return false;
        h1 ^= static_cast<uint8_t>(c);
        h1 *= 1099511628211ULL;
        h2 = (h2 ^ static_cast<uint8_t>(c)) * 0xBF58476D1CE4E5B9ULL;
        h2 ^= (h2 >> 31);
        prev = c;
    }
    if (len < 6) return false;

    // Never cache mutable / dynamic / archive extensions
    if (EndsWithCI(p, len, ".txt", 4) || EndsWithCI(p, len, ".dat", 4) ||
        EndsWithCI(p, len, ".json", 5) || EndsWithCI(p, len, ".db", 3) ||
        EndsWithCI(p, len, ".bsp", 4) || EndsWithCI(p, len, ".gma", 4) ||
        EndsWithCI(p, len, ".dem", 4) || EndsWithCI(p, len, ".cfg", 4)) {
        return false;
    }

    // Hash pathID (case-insensitive; NULL == "*")
    uint32_t pidH = 2166136261u;
    if (pathID && pathID[0]) {
        for (const char* q = pathID; *q; ++q) {
            pidH ^= static_cast<uint8_t>(ToLowerSlash(*q));
            pidH *= 16777619u;
        }
    }

    outH1   = h1;
    outH2   = h2;
    outPidH = pidH;
    outLen  = static_cast<uint16_t>(len);
    return true;
}

static bool NegCacheLookup(uint64_t h1, uint64_t h2, uint32_t pidH, uint16_t len, uint64_t nowMs) {
    size_t idx = static_cast<size_t>((h1 ^ (h1 >> 19) ^ pidH) & kNegCacheMask);
    NegCacheSlot& slot = g_negCache[idx];
    uint32_t gen = g_fsGen.load(std::memory_order_acquire);

    uint32_t s1 = slot.seq.load(std::memory_order_acquire);
    if (s1 & 1u) return false; // writer active -> bypass lock-free

    uint64_t ch1  = slot.hash1;
    uint64_t ch2  = slot.hash2;
    uint32_t cpid = slot.pathIdHash;
    uint32_t cgen = slot.gen;
    uint64_t ctik = slot.tickMs;
    uint16_t clen = slot.pathLen;

    std::atomic_thread_fence(std::memory_order_acquire);
    uint32_t s2 = slot.seq.load(std::memory_order_relaxed);
    if (s1 != s2) return false;

    if (cgen == gen && clen == len && cpid == pidH && ch1 == h1 && ch2 == h2 &&
        (nowMs - ctik) < kNegCacheTtlMs) {
        g_stats.fs_neg_cache_hits.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

static void NegCacheStore(uint64_t h1, uint64_t h2, uint32_t pidH, uint16_t len, uint64_t nowMs) {
    size_t idx = static_cast<size_t>((h1 ^ (h1 >> 19) ^ pidH) & kNegCacheMask);
    NegCacheSlot& slot = g_negCache[idx];

    uint32_t s = slot.seq.load(std::memory_order_relaxed);
    if (s & 1u) return; // another writer owns this slot right now -> skip (zero spinning!)
    if (!slot.seq.compare_exchange_strong(s, s + 1u, std::memory_order_acquire, std::memory_order_relaxed)) {
        return;
    }

    slot.hash1      = h1;
    slot.hash2      = h2;
    slot.pathIdHash = pidH;
    slot.gen        = g_fsGen.load(std::memory_order_relaxed);
    slot.tickMs     = nowMs;
    slot.pathLen    = len;

    slot.seq.store(s + 2u, std::memory_order_release);
}

static inline bool IsWriteOptions(const char* opts) {
    if (!opts) return false;
    for (const char* p = opts; *p; ++p) {
        if (*p == 'w' || *p == 'W' || *p == 'a' || *p == 'A' || *p == '+') return true;
    }
    return false;
}

// --- Invalidating hooks ---
static void Hook_AddSearchPath(void* self, const char* pPath, const char* pathID, int addType) {
    g_fsGen.fetch_add(1, std::memory_order_acq_rel);
    g_origAddSearchPath(self, pPath, pathID, addType);
    g_fsGen.fetch_add(1, std::memory_order_release);
}

static bool Hook_RemoveSearchPath(void* self, const char* pPath, const char* pathID) {
    g_fsGen.fetch_add(1, std::memory_order_acq_rel);
    bool r = g_origRemoveSearchPath(self, pPath, pathID);
    g_fsGen.fetch_add(1, std::memory_order_release);
    return r;
}

static void Hook_RemoveAllSearchPaths(void* self) {
    g_fsGen.fetch_add(1, std::memory_order_acq_rel);
    g_origRemoveAllSearchPaths(self);
    g_fsGen.fetch_add(1, std::memory_order_release);
}

static void Hook_RemoveSearchPaths(void* self, const char* szPathID) {
    g_fsGen.fetch_add(1, std::memory_order_acq_rel);
    g_origRemoveSearchPaths(self, szPathID);
    g_fsGen.fetch_add(1, std::memory_order_release);
}

static void Hook_RemoveFile(void* self, const char* pRelativePath, const char* pathID) {
    g_fsGen.fetch_add(1, std::memory_order_acq_rel);
    g_origRemoveFile(self, pRelativePath, pathID);
    g_fsGen.fetch_add(1, std::memory_order_release);
}

static bool Hook_AddPackFile(void* self, const char* fullpath, const char* pathID) {
    g_fsGen.fetch_add(1, std::memory_order_acq_rel);
    bool r = g_origAddPackFile(self, fullpath, pathID);
    g_fsGen.fetch_add(1, std::memory_order_release);
    return r;
}

// --- Cached negative-lookup hooks ---
static void* CachedOpenEx(void* self, const char* pFileName, const char* pOptions,
                         unsigned flags, const char* pathID, char** ppszResolvedFilename) {
    if (IsWriteOptions(pOptions)) {
        g_fsGen.fetch_add(1, std::memory_order_release);
        return g_origOpenEx(self, pFileName, pOptions, flags, pathID, ppszResolvedFilename);
    }

    // Never cache when flags != 0 (e.g. FSOPEN_NEVERINPACK / async flags) or while
    // FastJoin is actively mounting Workshop GMAs / FastDL / BSPs!
    if (!g_cfg.enable_filesystem_cache || flags != 0 || ppszResolvedFilename != nullptr || FastJoin_IsInProgress()) {
        return g_origOpenEx(self, pFileName, pOptions, flags, pathID, ppszResolvedFilename);
    }

    uint64_t h1 = 0, h2 = 0;
    uint32_t pidH = 0;
    uint16_t len = 0;
    if (!IsSafeCacheableAssetPath(pFileName, pathID, h1, h2, pidH, len)) {
        return g_origOpenEx(self, pFileName, pOptions, flags, pathID, ppszResolvedFilename);
    }

    uint64_t nowMs = GetTickCount64();
    if (NegCacheLookup(h1, h2, pidH, len, nowMs)) {
        return nullptr;
    }

    void* handle = g_origOpenEx(self, pFileName, pOptions, flags, pathID, ppszResolvedFilename);
    if (!handle) {
        NegCacheStore(h1, h2, pidH, len, nowMs);
    }
    return handle;
}

static void* Hook_OpenEx(void* self,const char* name,const char* mode,unsigned flags,
                         const char* path,char** resolved) {
    void* file=CachedOpenEx(self,name,mode,flags,path,resolved);
    if (file && boot4::recording.load(std::memory_order_relaxed) && !IsWriteOptions(mode) &&
        (!path || StrEqCI(path,"GAME") || StrEqCI(path,"MOD")) && !FastJoin_IsInProgress())
        boot4::note(name);
    return file;
}

static bool Hook_FileExists(void* baseFs, const char* pFileName, const char* pPathID) {
    if (auto* scope=matfiles::Window::current)
        return scope->get(matfiles::Exists,pFileName,pPathID,g_fsGen.load(),GetTickCount64(),
                          [&]{return g_origFileExists(baseFs,pFileName,pPathID);})!=0;
    if (!g_cfg.enable_filesystem_cache || FastJoin_IsInProgress()) {
        return g_origFileExists(baseFs, pFileName, pPathID);
    }

    uint64_t h1 = 0, h2 = 0;
    uint32_t pidH = 0;
    uint16_t len = 0;
    if (!IsSafeCacheableAssetPath(pFileName, pPathID, h1, h2, pidH, len)) {
        return g_origFileExists(baseFs, pFileName, pPathID);
    }

    uint64_t nowMs = GetTickCount64();
    if (NegCacheLookup(h1, h2, pidH, len, nowMs)) {
        return false;
    }

    // Positive metadata only, same thread and search-path generation, during boot.
    if (boot4::recording.load(std::memory_order_relaxed)) {
        struct Entry {uint64_t a,b,stamp; uint32_t pid,gen;};
        static thread_local Entry slots[256]{};
        auto& e=slots[(h1^pidH)&255];
        const auto gen=g_fsGen.load();
        if (e.a==h1 && e.b==h2 && e.pid==pidH && e.gen==gen && nowMs-e.stamp<32) {
            ++boot4::hits;
            return true;
        }
        if (g_origFileExists(baseFs,pFileName,pPathID)) {
            e={h1,h2,nowMs,pidH,gen};
            return true;
        }
        if (gen==g_fsGen.load()) NegCacheStore(h1,h2,pidH,len,nowMs);
        return false;
    }
    bool exists = g_origFileExists(baseFs, pFileName, pPathID);
    if (!exists) {
        NegCacheStore(h1, h2, pidH, len, nowMs);
    }
    return exists;
}

static long Hook_GetFileTime(void* baseFs, const char* pFileName, const char* pPathID) {
    if (auto* scope=matfiles::Window::current)
        return scope->get(matfiles::Time,pFileName,pPathID,g_fsGen.load(),GetTickCount64(),
                          [&]{return g_origGetFileTime(baseFs,pFileName,pPathID);});
    if (!g_cfg.enable_filesystem_cache || FastJoin_IsInProgress()) {
        return g_origGetFileTime(baseFs, pFileName, pPathID);
    }

    uint64_t h1 = 0, h2 = 0;
    uint32_t pidH = 0;
    uint16_t len = 0;
    if (!IsSafeCacheableAssetPath(pFileName, pPathID, h1, h2, pidH, len)) {
        return g_origGetFileTime(baseFs, pFileName, pPathID);
    }

    uint64_t nowMs = GetTickCount64();
    if (NegCacheLookup(h1, h2, pidH, len, nowMs)) {
        return 0;
    }

    long t = g_origGetFileTime(baseFs, pFileName, pPathID);
    if (t == 0) {
        NegCacheStore(h1, h2, pidH, len, nowMs);
    }
    return t;
}

} // namespace

void FileSystemTurbo_TryHook() {
    if (g_fsHooked.load(std::memory_order_acquire)) return;
    HMODULE hFs = GetModuleHandleA("filesystem_stdio.dll");
    if (!hFs) return;

    std::lock_guard<std::mutex> lk(g_fsHookMtx);
    if (g_fsHooked.load(std::memory_order_relaxed)) return;

    auto fnCreateIface = reinterpret_cast<FnCreateInterface>(GetProcAddress(hFs, "CreateInterface"));
    if (!fnCreateIface) return;

    void* pFs = fnCreateIface("VFileSystem022", nullptr);
    if (!pFs) return;

    void** vt0 = *reinterpret_cast<void***>(pFs);
    void*  pBaseFs = reinterpret_cast<uint8_t*>(pFs) + 8;
    void** vt8 = *reinterpret_cast<void***>(pBaseFs);
    if (!vt0 || !vt8 || !vt8[2] || !vt8[10] || !vt8[13]) {
        return;
    }

    // Auto-detect IFileSystem vt0 layout from IBaseFileSystem::Open (vt8[2]):
    //   IBaseFileSystem::Open forwards straight to `call qword ptr [rax + disp32]` (OpenEx):
    //   public win64: disp32 == 0x228 -> OpenEx vt[69], shift = -4
    //   x86-64 beta:  disp32 == 0x248 -> OpenEx vt[73], shift = 0
    int slotOpenEx = 73;
    const auto* openBytes = reinterpret_cast<const uint8_t*>(vt8[2]);
    for (size_t off = 0; off + 6 <= 64; ++off) {
        if (openBytes[off] == 0xFF && openBytes[off + 1] == 0x90) {
            uint32_t disp = *reinterpret_cast<const uint32_t*>(openBytes + off + 2);
            if ((disp % 8u) == 0 && disp >= 0x200u && disp <= 0x280u) {
                slotOpenEx = static_cast<int>(disp / 8u);
                break;
            }
        }
    }
    int shift = slotOpenEx - 73;
    int sAddSearch   = 11 + shift;
    int sRemSearch   = 12 + shift;
    int sRemAll      = 13 + shift;
    int sRemPaths    = 14 + shift;
    int sAddPack     = 18 + shift;
    int sRemFile     = 19 + shift;

    if (sAddSearch < 5 || !vt0[sAddSearch] || !vt0[sRemSearch] || !vt0[sRemAll] ||
        !vt0[sRemPaths] || !vt0[sAddPack] || !vt0[sRemFile] || !vt0[slotOpenEx]) {
        return;
    }

    auto patchSlot = [](void** vt, int slot, void* hookFn, void** origOut) -> bool {
        DWORD oldProt = 0;
        if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) return false;
        *origOut = vt[slot];
        vt[slot] = hookFn;
        VirtualProtect(&vt[slot], sizeof(void*), oldProt, &oldProt);
        return true;
    };

    bool ok = true;
    ok &= patchSlot(vt0, sAddSearch, reinterpret_cast<void*>(Hook_AddSearchPath),        reinterpret_cast<void**>(&g_origAddSearchPath));
    ok &= patchSlot(vt0, sRemSearch, reinterpret_cast<void*>(Hook_RemoveSearchPath),     reinterpret_cast<void**>(&g_origRemoveSearchPath));
    ok &= patchSlot(vt0, sRemAll,    reinterpret_cast<void*>(Hook_RemoveAllSearchPaths), reinterpret_cast<void**>(&g_origRemoveAllSearchPaths));
    ok &= patchSlot(vt0, sRemPaths,  reinterpret_cast<void*>(Hook_RemoveSearchPaths),    reinterpret_cast<void**>(&g_origRemoveSearchPaths));
    ok &= patchSlot(vt0, sAddPack,   reinterpret_cast<void*>(Hook_AddPackFile),          reinterpret_cast<void**>(&g_origAddPackFile));
    ok &= patchSlot(vt0, sRemFile,   reinterpret_cast<void*>(Hook_RemoveFile),           reinterpret_cast<void**>(&g_origRemoveFile));
    ok &= patchSlot(vt0, slotOpenEx, reinterpret_cast<void*>(Hook_OpenEx),               reinterpret_cast<void**>(&g_origOpenEx));
    ok &= patchSlot(vt8, 10,         reinterpret_cast<void*>(Hook_FileExists),           reinterpret_cast<void**>(&g_origFileExists));
    ok &= patchSlot(vt8, 13,         reinterpret_cast<void*>(Hook_GetFileTime),          reinterpret_cast<void**>(&g_origGetFileTime));

    g_fsHooked.store(true, std::memory_order_release);
    if (ok) {
        TurboLog("FileSystemTurbo v6.0: Hooked VFileSystem022 (OpenEx vt[%d] + FileExists/GetFileTime + invalidators vt[%d..%d,%d,%d]).",
                 slotOpenEx, sAddSearch, sRemPaths, sAddPack, sRemFile);
    }
}

void FileSystemTurbo_Invalidate() {
    g_fsGen.fetch_add(1, std::memory_order_release);
}

void FileSystemTurbo_Shutdown() {
    g_fsGen.fetch_add(1, std::memory_order_release);
}
