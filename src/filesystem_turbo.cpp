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
// A busy slot always falls through to Source. No blocking, spinning or
// allocations on a miss. Cache only exact queries from the same mount epoch.
// Never cache streamed assets in play or during Workshop/FastDL mounts.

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

// Keep the entire key. Source's archive lookups need not have the same
// case, slash, path-ID or mode semantics as Win32 loose files.
enum class Query : uint8_t { Exists, Time, ReadBinary, ReadText };
struct Probe {
    const char* name;
    size_t index;
    uint32_t generation;
    uint8_t length, kind;
};
struct Entry {
    uint64_t tick;
    uint32_t generation;
    uint8_t length, kind;
    char name[240];

    bool matches(const Probe& q,uint64_t now,uint64_t ttl) const {
        return generation==q.generation && kind==q.kind && length==q.length &&
               now-tick<ttl && !std::memcmp(name,q.name,q.length);
    }
    void store(const Probe& q,uint64_t now) {
        generation=q.generation;
        kind=q.kind;
        length=q.length;
        tick=now;
        std::memcpy(name,q.name,length);
    }
};
struct NegCacheSlot {
    Entry entry;
    std::atomic_flag busy{};
};
static NegCacheSlot g_negCache[kNegCacheSize]{};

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

static inline bool StrEqCI(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (ToLowerSlash(*a++) != ToLowerSlash(*b++)) return false;
    }
    return *a == '\0' && *b == '\0';
}

static bool makeProbe(const char* name,const char* pathID,Query query,Probe& q) {
    if (!name || !*name) return false;
    auto* p=name;
    if (*p=='.' && (p[1]=='/' || p[1]=='\\')) p+=2;
    const bool streamed=StartsWithCI(p,"materials/") || StartsWithCI(p,"models/") ||
                        StartsWithCI(p,"particles/");
    if (streamed) {
        if (EnginePatch_ClientActive()) return false;
    } else if (!StartsWithCI(p,"scripts/") && !StartsWithCI(p,"resource/") &&
               !StartsWithCI(p,"shaders/") && !StartsWithCI(p,"scenes/")) return false;

    // Unknown and writable search paths bypass the cache.
    uint8_t kind=static_cast<uint8_t>(query)*3;
    if (pathID) {
        if (!std::strcmp(pathID,"GAME")) ++kind;
        else if (!std::strcmp(pathID,"MOD")) kind+=2;
        else return false;
    }
    const auto n=std::strlen(name);
    if (n>240) return false;
    const std::string_view key(name,n);
    const auto index=(std::hash<std::string_view>{}(key) ^ (kind*0x9e37u)) & kNegCacheMask;
    q={name,index,g_fsGen.load(std::memory_order_acquire),uint8_t(n),kind};
    return true;
}

// Only exact, previously admitted keys can hit. Expensive filters are
// needed once on insertion, including for boot-only positive entries.
static bool cacheable(const Probe& q) {
    const std::string_view key(q.name,q.length);
    for (const std::string_view suffix:{".txt",".dat",".json",".db",".bsp",".gma",".dem",".cfg"})
        if (key.size()>=suffix.size() && key[key.size()-suffix.size()]=='.' &&
            StrEqCI(q.name+key.size()-suffix.size(),suffix.data())) return false;
    return key.find('*')==key.npos && key.find('?')==key.npos &&
           key.find(':')==key.npos && key.find("..")==key.npos;
}

static bool NegCacheLookup(const Probe& q,uint64_t now) {
    auto& slot=g_negCache[q.index];
    if (slot.busy.test_and_set(std::memory_order_acquire)) return false;
    const bool hit=slot.entry.matches(q,now,kNegCacheTtlMs);
    slot.busy.clear(std::memory_order_release);
    if (!hit || g_fsGen.load(std::memory_order_acquire)!=q.generation) return false;
    g_stats.fs_neg_cache_hits.fetch_add(1,std::memory_order_relaxed);
    return true;
}

static void NegCacheStore(const Probe& q,uint64_t now) {
    // Remember the generation observed BEFORE Source ran. A mount may
    // invalidate this query inside the original callback.
    if (!cacheable(q)) return;
    auto& slot=g_negCache[q.index];
    if (slot.busy.test_and_set(std::memory_order_acquire)) return;
    if (g_fsGen.load(std::memory_order_acquire)==q.generation) slot.entry.store(q,now);
    slot.busy.clear(std::memory_order_release);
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
    auto original=[&]{return g_origOpenEx(self,pFileName,pOptions,flags,pathID,ppszResolvedFilename);};
    if (IsWriteOptions(pOptions)) {
        g_fsGen.fetch_add(1,std::memory_order_acq_rel);
        void* result=original();
        g_fsGen.fetch_add(1,std::memory_order_release);
        return result;
    }
    if (!g_cfg.enable_filesystem_cache || flags || ppszResolvedFilename || FastJoin_IsInProgress() ||
        !pOptions || (std::strcmp(pOptions,"rb") && std::strcmp(pOptions,"r"))) return original();

    Probe q;
    if (!makeProbe(pFileName,pathID,pOptions[1]?Query::ReadBinary:Query::ReadText,q)) return original();
    const auto now=GetTickCount64();
    if (NegCacheLookup(q,now)) return nullptr;
    void* handle=original();
    if (!handle) NegCacheStore(q,now);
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

    Probe q;
    if (!makeProbe(pFileName,pPathID,Query::Exists,q)) return g_origFileExists(baseFs,pFileName,pPathID);
    const auto now=GetTickCount64();
    if (NegCacheLookup(q,now)) return false;

    // Positive metadata only, same thread and search-path generation, during boot.
    Entry* positive=nullptr;
    if (boot4::recording.load(std::memory_order_relaxed)) {
        static thread_local Entry slots[64]{};
        positive=&slots[q.index&63];
        if (positive->matches(q,now,32) && q.generation==g_fsGen.load(std::memory_order_acquire)) {
            boot4::hits.fetch_add(1,std::memory_order_relaxed);
            return true;
        }
    }
    const bool result=g_origFileExists(baseFs,pFileName,pPathID);
    if (!result) NegCacheStore(q,now);
    else if (positive && cacheable(q)) positive->store(q,now);
    return result;
}

static long Hook_GetFileTime(void* baseFs, const char* pFileName, const char* pPathID) {
    if (auto* scope=matfiles::Window::current)
        return scope->get(matfiles::Time,pFileName,pPathID,g_fsGen.load(),GetTickCount64(),
                          [&]{return g_origGetFileTime(baseFs,pFileName,pPathID);});
    if (!g_cfg.enable_filesystem_cache || FastJoin_IsInProgress()) {
        return g_origGetFileTime(baseFs, pFileName, pPathID);
    }

    Probe q;
    if (!makeProbe(pFileName,pPathID,Query::Time,q)) return g_origGetFileTime(baseFs,pFileName,pPathID);
    const auto now=GetTickCount64();
    if (NegCacheLookup(q,now)) return 0;
    const long result=g_origGetFileTime(baseFs,pFileName,pPathID);
    if (!result) NegCacheStore(q,now);
    return result;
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
    int slotOpenEx = 0;
    const auto* openBytes = reinterpret_cast<const uint8_t*>(vt8[2]);
    for (size_t off = 0; off + 6 <= 64; ++off) {
        if (openBytes[off] == 0xFF && openBytes[off + 1] == 0x90) {
            uint32_t disp;
            std::memcpy(&disp,openBytes+off+2,sizeof(disp));
            if (disp==0x228u || disp==0x248u) {
                slotOpenEx = static_cast<int>(disp / 8u);
                break;
            }
        }
    }
    if (!slotOpenEx) {
        g_fsHooked.store(true,std::memory_order_release);
        TurboLog("FileSystemTurbo: Unknown VFileSystem022 layout. Keeping engine callbacks.");
        return;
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
    // Never install cached reads without every mount and write invalidator.
    ok = ok && patchSlot(vt0,slotOpenEx,reinterpret_cast<void*>(Hook_OpenEx),reinterpret_cast<void**>(&g_origOpenEx));
    ok = ok && patchSlot(vt8,10,reinterpret_cast<void*>(Hook_FileExists),reinterpret_cast<void**>(&g_origFileExists));
    ok = ok && patchSlot(vt8,13,reinterpret_cast<void*>(Hook_GetFileTime),reinterpret_cast<void**>(&g_origGetFileTime));

    g_fsHooked.store(true, std::memory_order_release);
    if (ok) {
        TurboLog("FileSystemTurbo: Hooked VFileSystem022 (OpenEx vt[%d] + FileExists/GetFileTime + invalidators vt[%d..%d,%d,%d]).",
                 slotOpenEx, sAddSearch, sRemPaths, sAddPack, sRemFile);
    } else TurboLog("FileSystemTurbo: Partial initialization. Unavailable queries use engine callbacks.");
}

void FileSystemTurbo_Invalidate() {
    g_fsGen.fetch_add(1, std::memory_order_release);
}

void FileSystemTurbo_Shutdown() {
    g_fsGen.fetch_add(1, std::memory_order_release);
}
