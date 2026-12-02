#include "config.h"
#include <tlhelp32.h>
#include <mmsystem.h>
#include <vector>
#include <algorithm>
#include <mutex>
#include <atomic>
#include <cstring>
#include <cstdio>

// ---------------------------------------------------------------------------
// NT / Win32 Undocumented Helpers
// ---------------------------------------------------------------------------
using FnNtSetTimerResolution = LONG (NTAPI*)(ULONG DesiredResolution, BOOLEAN SetResolution, PULONG CurrentResolution);
using FnNtQueryInfoThread    = LONG (NTAPI*)(HANDLE ThreadHandle, ULONG ThreadInfoClass, PVOID ThreadInfo, ULONG ThreadInfoLen, PULONG ReturnLen);
static constexpr ULONG kThreadQuerySetWin32StartAddress = 9;

// ---------------------------------------------------------------------------
// CPU Hybrid Topology (P-Cores vs E-Cores)
// ---------------------------------------------------------------------------
struct CpuTopology {
    DWORD_PTR pCoreMask = 0;
    DWORD_PTR eCoreMask = 0;
    DWORD_PTR allMask   = 0;
    uint32_t  pCorePhysicalCount = 0;
    uint32_t  pCoreLogicalCount  = 0;
    uint32_t  eCoreCount         = 0;
    uint32_t  totalLogical       = 0;
    uint8_t   pCorePrimaryCpus[64] = {};
    bool      isHybrid           = false;
};

static CpuTopology g_topo;
static DWORD       g_mainThreadId   = 0;
static std::atomic<DWORD> g_renderThreadId{0};
static std::atomic<bool>  g_running{false};
static HANDLE      g_watcherThread  = nullptr;
static bool        g_bannerPrinted  = false;

static void DetectCpuTopology() {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len == 0) return;

    std::vector<uint8_t> buf(len);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
        reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) {
        return;
    }

    // Pass 1: find maximum EfficiencyClass (Intel hybrid: P-cores=1, E-cores=0)
    BYTE maxEff = 0;
    BYTE minEff = 255;
    size_t off = 0;
    while (off < len) {
        auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (info->Relationship == RelationProcessorCore) {
            if (info->Processor.EfficiencyClass > maxEff) maxEff = info->Processor.EfficiencyClass;
            if (info->Processor.EfficiencyClass < minEff) minEff = info->Processor.EfficiencyClass;
        }
        off += info->Size;
    }

    g_topo.isHybrid = (maxEff > minEff);

    // Pass 2: build P-core and E-core masks (Group 0)
    off = 0;
    while (off < len) {
        auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (info->Relationship == RelationProcessorCore && info->Processor.GroupCount > 0 && info->Processor.GroupMask[0].Group == 0) {
            DWORD_PTR mask = info->Processor.GroupMask[0].Mask;
            uint32_t bits = 0;
            uint8_t firstBit = 255;
            for (uint8_t b = 0; b < 64; ++b) {
                if (mask & (DWORD_PTR(1) << b)) {
                    if (firstBit == 255) firstBit = b;
                    ++bits;
                }
            }
            g_topo.allMask |= mask;
            g_topo.totalLogical += bits;
            if (info->Processor.EfficiencyClass == maxEff) {
                g_topo.pCoreMask |= mask;
                g_topo.pCoreLogicalCount += bits;
                if (g_topo.pCorePhysicalCount < 64 && firstBit != 255) {
                    g_topo.pCorePrimaryCpus[g_topo.pCorePhysicalCount] = firstBit;
                }
                g_topo.pCorePhysicalCount++;
            } else {
                g_topo.eCoreMask |= mask;
                g_topo.eCoreCount += bits;
            }
        }
        off += info->Size;
    }

    if (g_topo.pCoreMask == 0) {
        DWORD_PTR procMask = 0, sysMask = 0;
        GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask);
        g_topo.pCoreMask = procMask;
        g_topo.allMask   = procMask;
    }

    TurboLog("CPU Topology: hybrid=%d, P-cores=%u (%u logical, mask=0x%llX), E-cores=%u (mask=0x%llX), total=%u",
             g_topo.isHybrid ? 1 : 0,
             g_topo.pCorePhysicalCount, g_topo.pCoreLogicalCount, (unsigned long long)g_topo.pCoreMask,
             g_topo.eCoreCount, (unsigned long long)g_topo.eCoreMask, g_topo.totalLogical);
}

static void PinThreadToPCores(DWORD tid, int priority, uint32_t idealCoreSlot) {
    if (!g_cfg.enable_hybrid_affinity || g_topo.pCoreMask == 0) return;
    HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h) return;
    SetThreadAffinityMask(h, g_topo.pCoreMask);
    if (g_topo.pCorePhysicalCount > 0) {
        DWORD ideal = g_topo.pCorePrimaryCpus[idealCoreSlot % g_topo.pCorePhysicalCount];
        SetThreadIdealProcessor(h, ideal);
    }
    SetThreadPriority(h, priority);
    CloseHandle(h);
}

static void DemoteThreadToECores(DWORD tid) {
    if (!g_cfg.enable_hybrid_affinity) return;
    HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h) return;
    if (g_topo.eCoreMask != 0) {
        SetThreadAffinityMask(h, g_topo.eCoreMask);
    }
    SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
    CloseHandle(h);
}

// ---------------------------------------------------------------------------
// Module Helper & Signature Scanner
// ---------------------------------------------------------------------------
static bool AddressInModule(uintptr_t addr, const char* modName) {
    HMODULE h = GetModuleHandleA(modName);
    if (!h) return false;
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(h);
    auto* nt  = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(h) + dos->e_lfanew);
    uintptr_t start = reinterpret_cast<uintptr_t>(h);
    uintptr_t end   = start + nt->OptionalHeader.SizeOfImage;
    return addr >= start && addr < end;
}

static uint8_t* FindPatternInModule(HMODULE hMod, const int16_t* pat, size_t patLen) {
    if (!hMod) return nullptr;
    auto* base = reinterpret_cast<uint8_t*>(hMod);
    auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;

    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
        uint8_t* start = base + sec->VirtualAddress;
        size_t   size  = sec->Misc.VirtualSize;
        if (size < patLen) continue;
        for (size_t pos = 0; pos <= size - patLen; ++pos) {
            bool match = true;
            for (size_t j = 0; j < patLen; ++j) {
                if (pat[j] >= 0 && start[pos + j] != static_cast<uint8_t>(pat[j])) {
                    match = false;
                    break;
                }
            }
            if (match) return start + pos;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// 1. vstdlib.dll CGlobalThreadPool::Start Binary Patch (4-thread cap unlock)
// ---------------------------------------------------------------------------
using FnIThreadPool_NumThreads = int (*)(void* self);

static void PatchGlobalThreadPool() {
    if (!g_cfg.enable_threadpool_unlock) return;

    HMODULE hVstd = GetModuleHandleA("vstdlib.dll");
    if (!hVstd) {
        TurboLog("ThreadPool: vstdlib.dll not loaded yet.");
        return;
    }

    // Verified pattern across GMod x64 builds (both main & x86-64 beta):
    //   45 85 ??                 test r8d/r9d, r8d/r9d
    //   78 07                    js +7
    //   44 89 ?? 24 20           mov [rsp+0x20], r8d/r9d
    //   EB 08                    jmp +8
    //   C7 44 24 24 04 00 00 00  mov dword ptr [rsp+0x24], 4   <-- HARDCODED 4-THREAD CAP!
    static const int16_t kCapPattern[] = {
        0x45, 0x85, -1,
        0x78, 0x07,
        0x44, 0x89, -1, 0x24, 0x20,
        0xEB, 0x08,
        0xC7, 0x44, 0x24, 0x24, 0x04, 0x00, 0x00, 0x00
    };

    uint32_t targetThreads = 8;
    if (g_cfg.threadpool_max_threads > 0) {
        targetThreads = static_cast<uint32_t>(std::clamp(g_cfg.threadpool_max_threads, 4, 16));
    } else if (g_topo.pCorePhysicalCount > 0) {
        targetThreads = std::clamp(g_topo.pCorePhysicalCount + 2u, 6u, 12u);
    }

    uint8_t* hit = FindPatternInModule(hVstd, kCapPattern, sizeof(kCapPattern) / sizeof(kCapPattern[0]));
    if (hit) {
        uint8_t* immPtr = hit + 16; // points to 04 00 00 00
        DWORD oldProt = 0;
        if (VirtualProtect(immPtr, sizeof(uint32_t), PAGE_EXECUTE_READWRITE, &oldProt)) {
            *reinterpret_cast<uint32_t*>(immPtr) = targetThreads;
            VirtualProtect(immPtr, sizeof(uint32_t), oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), immPtr, sizeof(uint32_t));
            TurboLog("ThreadPool: Patched vstdlib.dll CGlobalThreadPool::Start cap 4 -> %u at %p", targetThreads, immPtr);
        }
    } else {
        TurboLog("ThreadPool: CGlobalThreadPool::Start cap pattern not found (already patched or version differs).");
    }

    // Query live g_pThreadPool->NumThreads() (verified vtable[7] = +0x82a0 -> [rcx+0x148])
    auto** ppPool = reinterpret_cast<void**>(GetProcAddress(hVstd, "g_pThreadPool"));
    if (ppPool && *ppPool) {
        void* pool = *ppPool;
        void** vt = *reinterpret_cast<void***>(pool);
        auto fnNumThreads = reinterpret_cast<FnIThreadPool_NumThreads>(vt[7]);
        int n = fnNumThreads(pool);
        g_stats.threadpool_threads.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
        TurboLog("ThreadPool: g_pThreadPool=%p current NumThreads()=%d", pool, n);
    }
}

// ---------------------------------------------------------------------------
// 2. VEngineCvar007 / 004 Native ConVar Enforcer (MUST run on Main Thread!)
// ---------------------------------------------------------------------------
using FnCreateInterface = void* (*)(const char* name, int* returnCode);
using FnICvar_FindVar   = void* (*)(void* icvar, const char* name);
using FnConVar_GetInt   = int   (*)(void* convar);
using FnConVar_SetInt   = void  (*)(void* convar, int val);

static void SetConVarInt(void* icvar, FnICvar_FindVar fnFindVar, bool isCvar007, const char* name, int value, int& appliedCount) {
    void* cv = fnFindVar(icvar, name);
    if (!cv) return;
    // ConVar->m_pParent is at +0x38 in both VEngineCvar004 and VEngineCvar007
    void* parent = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(cv) + 0x38);
    if (parent) cv = parent;

    void** vt = *reinterpret_cast<void***>(cv);
    int curVal = 0;
    if (isCvar007) {
        // Verified in x86-64 beta vstdlib.dll: ConVar[13]=GetInt() (XOR-obfuscated), ConVar[16]=SetValue(int)
        curVal = reinterpret_cast<FnConVar_GetInt>(vt[13])(cv);
        if (curVal == value) return;
        reinterpret_cast<FnConVar_SetInt>(vt[16])(cv, value);
    } else {
        // Legacy VEngineCvar004: m_nValue plain at +0x58, ConVar[12]=SetValue(int)
        curVal = *reinterpret_cast<int*>(reinterpret_cast<uintptr_t>(cv) + 0x58);
        if (curVal == value) return;
        reinterpret_cast<FnConVar_SetInt>(vt[12])(cv, value);
    }
    ++appliedCount;
    TurboLog("CVar: %s %d -> %d", name, curVal, value);
}

static void ApplyEngineCVarsMainThread(const char* phase) {
    if (!g_cfg.enable_cvar_enforcer) return;

    HMODULE hVstd = GetModuleHandleA("vstdlib.dll");
    if (!hVstd) return;
    auto fnCreateIface = reinterpret_cast<FnCreateInterface>(GetProcAddress(hVstd, "CreateInterface"));
    if (!fnCreateIface) return;

    bool isCvar007 = false;
    void* icvar = fnCreateIface("VEngineCvar007", nullptr);
    if (icvar) {
        isCvar007 = true;
    } else {
        icvar = fnCreateIface("VEngineCvar004", nullptr);
    }
    if (!icvar) return;

    // Verified CCvar::FindVar: vtable[16] on VEngineCvar007, vtable[12] on VEngineCvar004
    void** vt = *reinterpret_cast<void***>(icvar);
    auto fnFindVar = reinterpret_cast<FnICvar_FindVar>(vt[isCvar007 ? 16 : 12]);

    int applied = 0;

    // Verified real multithreading pipeline ConVars present in GMod x64 binaries:
    SetConVarInt(icvar, fnFindVar, isCvar007, "gmod_mcore_test",          1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "mat_queue_mode",           2, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "cl_threaded_bone_setup",   1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "r_threaded_particles",     1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "r_queued_ropes",           1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "r_queued_decals",          1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "r_queued_post_processing", 1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "studio_queue_mode",        1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "snd_async_fullyasync",     1, applied);

    // Zero-visual-loss CPU/GPU pipeline wins:
    SetConVarInt(icvar, fnFindVar, isCvar007, "r_fastzreject",                 1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "mat_software_aa_strength_vgui", 0, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "mat_powersavingsmode",          0, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "cl_forcepreload",               1, applied);

    // High-impact DarkRP CPU/draw-call savers (100-player servers):
    if (g_cfg.aggressive_darkrp_visuals) {
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_shadowrendertotexture", 0, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_shadowmaxrendered",     8, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_drawmodeldecals",       0, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_maxmodeldecal",         0, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_teeth",                 0, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_eyes",                  0, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_flex",                  0, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_WaterDrawReflection",   0, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_WaterDrawRefraction",   0, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "cl_ejectbrass",           0, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "muzzleflash_light",       0, applied);
    }

    if (g_cfg.disable_3dsky) {
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_3dsky", 0, applied);
    }

    // Maximize Source CNetChan throughput for downloading thousands of server Lua files & FastDL
    if (g_cfg.enable_network_turbo) {
        SetConVarInt(icvar, fnFindVar, isCvar007, "rate",                     1048576, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_splitpacket_maxrate",  1048576, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_splitrate",            4,       applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_maxroutable",          1260,    applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_maxfragments",         1260,    applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_queued_packet_thread", 1,       applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_compresspackets",      1,       applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "cl_cmdrate",               66,      applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "cl_updaterate",            66,      applied);
    }

    if (applied > 0) {
        TurboLog("CVar Enforcer [%s/%s]: applied %d engine optimizations.",
                 phase, isCvar007 ? "VEngineCvar007" : "VEngineCvar004", applied);
    }
}

// ---------------------------------------------------------------------------
// 3. lua_shared.dll LuaJIT 2.1.0-beta3 Native VM & GC Turbo Hook
// ---------------------------------------------------------------------------
using FnCreateLuaInterface = void*     (*)(void* pLuaShared, unsigned char stateType, bool renew);
using FnGetLuaInterface    = void*     (*)(void* pLuaShared, unsigned char stateType);
using FnLuaInterfaceInit   = uintptr_t (*)(void* pLuaIface, void* pCallback, bool bLoadStandardLibraries);

using FnLuaGetTop     = int         (*)(void* L);
using FnLuaSetTop     = void        (*)(void* L, int idx);
using FnLuaLoadString = int         (*)(void* L, const char* s);
using FnLuaPCall      = int         (*)(void* L, int nargs, int nresults, int errfunc);
using FnLuaToLString  = const char* (*)(void* L, int idx, size_t* len);
using FnLuaGC         = int         (*)(void* L, int what, int data);
using FnLuaJITSetMode = int         (*)(void* L, int idx, int mode);

static constexpr int kLUA_GCSETPAUSE   = 6;
static constexpr int kLUA_GCSETSTEPMUL = 7;
static constexpr int kLUAJIT_MODE_ENGINE = 0x0000;
static constexpr int kLUAJIT_MODE_ON     = 0x0100;

static FnCreateLuaInterface g_origCreateLuaInterface = nullptr;
static FnLuaInterfaceInit   g_origLuaInterfaceInit   = nullptr;
static FnLuaGetTop          g_lua_gettop             = nullptr;
static FnLuaSetTop          g_lua_settop             = nullptr;
static FnLuaLoadString      g_luaL_loadstring        = nullptr;
static FnLuaPCall           g_lua_pcall              = nullptr;
static FnLuaToLString       g_lua_tolstring          = nullptr;
static FnLuaGC              g_lua_gc                 = nullptr;
static FnLuaJITSetMode      g_luaJIT_setmode         = nullptr;

static std::atomic<bool> g_luaSharedHooked{false};
static std::atomic<bool> g_luaInitHooked{false};
static std::mutex        g_luaHookMutex;

static void TuneLuaJITStateMainThread(void* L) {
    if (!L || !g_cfg.enable_luajit_turbo) return;

    if (g_luaJIT_setmode) {
        g_luaJIT_setmode(L, 0, kLUAJIT_MODE_ENGINE | kLUAJIT_MODE_ON);
    }

    if (g_lua_gc) {
        g_lua_gc(L, kLUA_GCSETPAUSE,   g_cfg.luajit_gc_pause);
        g_lua_gc(L, kLUA_GCSETSTEPMUL, g_cfg.luajit_gc_stepmul);
    }

    if (g_lua_gettop && g_lua_settop && g_luaL_loadstring && g_lua_pcall) {
        int savedTop = g_lua_gettop(L);

        char script[768];
        snprintf(script, sizeof(script),
            "if jit then "
            "  jit.on() "
            "  if jit.opt and jit.opt.start then "
            "    jit.opt.start("
            "      'maxtrace=%d','maxrecord=16000','maxirconst=2000',"
            "      'maxside=400','maxsnap=1000','sizemcode=128',"
            "      'maxmcode=%d','hotloop=20','hotexit=5',"
            "      'loopunroll=30','instunroll=10','callunroll=10',"
            "      'recunroll=4','tryside=16'"
            "    ) "
            "  end "
            "end",
            g_cfg.luajit_maxtrace, g_cfg.luajit_maxmcode_kb);

        if (g_luaL_loadstring(L, script) == 0) {
            if (g_lua_pcall(L, 0, 0, 0) == 0) {
                uint64_t n = g_stats.luajit_states_patched.fetch_add(1, std::memory_order_relaxed) + 1;
                TurboLog("LuaJIT Turbo: Tuned lua_State=%p (#%llu: maxmcode=%dKB, maxtrace=%d, GC pause=%d stepmul=%d)",
                         L, (unsigned long long)n, g_cfg.luajit_maxmcode_kb, g_cfg.luajit_maxtrace,
                         g_cfg.luajit_gc_pause, g_cfg.luajit_gc_stepmul);
            } else {
                const char* err = g_lua_tolstring ? g_lua_tolstring(L, -1, nullptr) : "unknown";
                TurboLog("LuaJIT Turbo: pcall failed on %p: %s", L, err ? err : "null");
            }
        }
        g_lua_settop(L, savedTop);
    }
}

static uintptr_t Hook_LuaInterface_Init(void* pLuaIface, void* pCallback, bool bLoadStdLibs) {
    uintptr_t ret = g_origLuaInterfaceInit(pLuaIface, pCallback, bLoadStdLibs);
    if (pLuaIface) {
        // Verified in GMod x64 lua_shared.dll: lua_State* is at +0x08
        void* L = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pLuaIface) + 8);
        if (L) {
            TuneLuaJITStateMainThread(L);
        }
    }
    // Also re-enforce engine CVars on Main Thread whenever a new Lua state (e.g. DarkRP client) initializes!
    ApplyEngineCVarsMainThread("LuaInit");
    return ret;
}

static void HookLuaInterfaceVTable(void* pLuaIface) {
    if (!pLuaIface || g_luaInitHooked.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_luaHookMutex);
    if (g_luaInitHooked.load(std::memory_order_relaxed)) return;

    void** vt = *reinterpret_cast<void***>(pLuaIface);
    if (!vt) return;
    // Verified CLuaInterface::Init is vtable[55] (+0xaab0 in lua_shared.dll)
    constexpr size_t kInitIdx = 55;
    DWORD oldProt = 0;
    if (VirtualProtect(&vt[kInitIdx], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origLuaInterfaceInit = reinterpret_cast<FnLuaInterfaceInit>(vt[kInitIdx]);
        vt[kInitIdx] = reinterpret_cast<void*>(Hook_LuaInterface_Init);
        VirtualProtect(&vt[kInitIdx], sizeof(void*), oldProt, &oldProt);
        g_luaInitHooked.store(true, std::memory_order_release);
        TurboLog("LuaJIT Turbo: Hooked CLuaInterface::Init (vtable[55], orig=%p)", g_origLuaInterfaceInit);
    }
}

static void* Hook_CreateLuaInterface(void* pLuaShared, unsigned char stateType, bool renew) {
    void* iface = g_origCreateLuaInterface(pLuaShared, stateType, renew);
    if (iface) {
        TurboLog("LuaJIT Turbo: CreateLuaInterface(type=%u, renew=%d) -> %p", stateType, renew ? 1 : 0, iface);
        HookLuaInterfaceVTable(iface);
    }
    return iface;
}

static void TryHookLuaShared() {
    if (!g_cfg.enable_luajit_turbo || g_luaSharedHooked.load(std::memory_order_acquire)) return;

    HMODULE hLua = GetModuleHandleA("lua_shared.dll");
    if (!hLua) return;

    std::lock_guard<std::mutex> lk(g_luaHookMutex);
    if (g_luaSharedHooked.load(std::memory_order_relaxed)) return;

    auto fnCreateIface = reinterpret_cast<FnCreateInterface>(GetProcAddress(hLua, "CreateInterface"));
    if (!fnCreateIface) return;

    void* pLuaShared = fnCreateIface("LUASHARED003", nullptr);
    if (!pLuaShared) return;

    g_lua_gettop      = reinterpret_cast<FnLuaGetTop>(GetProcAddress(hLua, "lua_gettop"));
    g_lua_settop      = reinterpret_cast<FnLuaSetTop>(GetProcAddress(hLua, "lua_settop"));
    g_luaL_loadstring = reinterpret_cast<FnLuaLoadString>(GetProcAddress(hLua, "luaL_loadstring"));
    g_lua_pcall       = reinterpret_cast<FnLuaPCall>(GetProcAddress(hLua, "lua_pcall"));
    g_lua_tolstring   = reinterpret_cast<FnLuaToLString>(GetProcAddress(hLua, "lua_tolstring"));
    g_lua_gc          = reinterpret_cast<FnLuaGC>(GetProcAddress(hLua, "lua_gc"));
    g_luaJIT_setmode  = reinterpret_cast<FnLuaJITSetMode>(GetProcAddress(hLua, "luaJIT_setmode"));

    // Verified CLuaShared vtable: [4]=CreateLuaInterface, [6]=GetLuaInterface
    void** vt = *reinterpret_cast<void***>(pLuaShared);
    DWORD oldProt = 0;
    if (VirtualProtect(&vt[4], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origCreateLuaInterface = reinterpret_cast<FnCreateLuaInterface>(vt[4]);
        vt[4] = reinterpret_cast<void*>(Hook_CreateLuaInterface);
        VirtualProtect(&vt[4], sizeof(void*), oldProt, &oldProt);
        g_luaSharedHooked.store(true, std::memory_order_release);
        TurboLog("LuaJIT Turbo: Hooked CLuaShared::CreateLuaInterface (vtable[4], orig=%p)", g_origCreateLuaInterface);
    }

    // If Menu/Client LuaInterface already exists, hook CLuaInterface::Init on its class vtable right away
    auto fnGetIface = reinterpret_cast<FnGetLuaInterface>(vt[6]);
    for (unsigned char t = 0; t <= 2; ++t) {
        void* existing = fnGetIface(pLuaShared, t);
        if (existing) {
            HookLuaInterfaceVTable(existing);
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// 4. Background Watcher: Thread Affinity Sweep + Chromium Subprocess Demotion
// ---------------------------------------------------------------------------
static void SweepThreadsAndSubprocesses() {
    DWORD myPid = GetCurrentProcessId();

    // 4a. Demote child Chromium/CEF renderer processes (gmod_win64.exe --type=...)
    if (g_cfg.demote_chromium_subprocesses) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe)) {
                do {
                    if (pe.th32ParentProcessID == myPid && pe.th32ProcessID != myPid) {
                        HANDLE hChild = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                        if (hChild) {
                            SetPriorityClass(hChild, BELOW_NORMAL_PRIORITY_CLASS);
                            if (g_cfg.enable_hybrid_affinity && g_topo.eCoreMask != 0) {
                                SetProcessAffinityMask(hChild, g_topo.eCoreMask);
                            }
                            CloseHandle(hChild);
                        }
                    }
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
    }

    // 4b. Sweep threads inside gmod_win64.exe
    if (!g_cfg.enable_hybrid_affinity) return;

    static FnNtQueryInfoThread fnNtQueryThread = reinterpret_cast<FnNtQueryInfoThread>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    if (!fnNtQueryThread) return;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    DWORD renderTid = g_renderThreadId.load(std::memory_order_relaxed);
    DWORD myTid     = GetCurrentThreadId();
    uint32_t workerSlot = 2;

    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != myPid) continue;
            if (te.th32ThreadID == myTid) continue;

            if (te.th32ThreadID == g_mainThreadId) {
                PinThreadToPCores(te.th32ThreadID, THREAD_PRIORITY_HIGHEST, 0);
                continue;
            }
            if (renderTid != 0 && te.th32ThreadID == renderTid) {
                PinThreadToPCores(te.th32ThreadID, THREAD_PRIORITY_ABOVE_NORMAL, 1);
                continue;
            }

            HANDLE hTh = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, FALSE, te.th32ThreadID);
            if (!hTh) continue;

            uintptr_t startAddr = 0;
            if (fnNtQueryThread(hTh, kThreadQuerySetWin32StartAddress, &startAddr, sizeof(startAddr), nullptr) == 0 && startAddr != 0) {
                if (AddressInModule(startAddr, "libcef.dll") ||
                    AddressInModule(startAddr, "html_chromium.dll") ||
                    AddressInModule(startAddr, "chrome_elf.dll") ||
                    AddressInModule(startAddr, "bass.dll") ||
                    AddressInModule(startAddr, "vaudio_speex.dll")) {
                    if (g_topo.eCoreMask != 0) {
                        SetThreadAffinityMask(hTh, g_topo.eCoreMask);
                    }
                    SetThreadPriority(hTh, THREAD_PRIORITY_BELOW_NORMAL);
                } else if (AddressInModule(startAddr, "d3d9_dxvk.dll") ||
                           AddressInModule(startAddr, "materialsystem.dll") ||
                           AddressInModule(startAddr, "vstdlib.dll") ||
                           AddressInModule(startAddr, "studiorender.dll")) {
                    SetThreadAffinityMask(hTh, g_topo.pCoreMask);
                    if (g_topo.pCorePhysicalCount > 0) {
                        SetThreadIdealProcessor(hTh, g_topo.pCorePrimaryCpus[workerSlot % g_topo.pCorePhysicalCount]);
                        ++workerSlot;
                    }
                }
            }
            CloseHandle(hTh);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

static DWORD WINAPI WatcherThreadProc(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    if (g_topo.eCoreMask != 0) {
        SetThreadAffinityMask(GetCurrentThread(), g_topo.eCoreMask);
    }

    int tick = 0;
    while (g_running.load(std::memory_order_relaxed)) {
        TryHookLuaShared();
        WorkshopTurbo_TryHook();
        if (tick % 3 == 0) {
            SweepThreadsAndSubprocesses();
        }
        ++tick;
        Sleep(500);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Lifecycle & Telemetry
// ---------------------------------------------------------------------------
static LARGE_INTEGER g_qpcFreq{};
static LARGE_INTEGER g_lastReportQpc{};
static LARGE_INTEGER g_lastFrameQpc{};
static uint64_t      g_prevFrames        = 0;
static uint64_t      g_prevDrawCalls     = 0;
static uint64_t      g_prevStateTotal    = 0;
static uint64_t      g_prevStateFiltered = 0;
static double        g_worstFrameMs      = 0.0;

void EnginePatch_Init() {
    QueryPerformanceFrequency(&g_qpcFreq);
    QueryPerformanceCounter(&g_lastReportQpc);
    g_lastFrameQpc = g_lastReportQpc;

    g_mainThreadId = GetCurrentThreadId();
    DetectCpuTopology();

    if (g_cfg.high_process_priority) {
        SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
        TurboLog("Process priority set to HIGH_PRIORITY_CLASS.");
    }

    if (g_cfg.timer_resolution_05ms) {
        timeBeginPeriod(1);
        auto fnNtTimer = reinterpret_cast<FnNtSetTimerResolution>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetTimerResolution"));
        if (fnNtTimer) {
            ULONG cur = 0;
            fnNtTimer(5000, TRUE, &cur); // 0.5 ms
            TurboLog("Windows timer resolution set to 0.5ms (current=%.2fms).", cur / 10000.0);
        }
    }

    PinThreadToPCores(g_mainThreadId, THREAD_PRIORITY_HIGHEST, 0);
    PatchGlobalThreadPool();
    TryHookLuaShared();
    WorkshopTurbo_TryHook();
    ApplyEngineCVarsMainThread("Startup");

    g_running.store(true, std::memory_order_release);
    g_watcherThread = CreateThread(nullptr, 0, WatcherThreadProc, nullptr, 0, nullptr);
}

void EnginePatch_OnPresent(DWORD renderThreadId) {
    DWORD prevRender = g_renderThreadId.exchange(renderThreadId, std::memory_order_relaxed);
    if (prevRender != renderThreadId && renderThreadId != g_mainThreadId) {
        PinThreadToPCores(renderThreadId, THREAD_PRIORITY_ABOVE_NORMAL, 1);
        TurboLog("Pinned dedicated Render Thread (TID=%lu) to P-core slot #1.", renderThreadId);
    }

    uint64_t frames = g_stats.frames.fetch_add(1, std::memory_order_relaxed) + 1;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    double dtMs = (double)(now.QuadPart - g_lastFrameQpc.QuadPart) * 1000.0 / (double)g_qpcFreq.QuadPart;
    g_lastFrameQpc = now;
    if (dtMs > g_worstFrameMs && dtMs < 5000.0) {
        g_worstFrameMs = dtMs;
    }

    if (!g_bannerPrinted && frames == 60 && g_cfg.print_console_banner) {
        g_bannerPrinted = true;
        TurboConsoleMsg(
            "[GModTurbo] Active | Backend: %s | StateCache: %s | CPU: %uP/%uE | PoolThreads: %u | LuaJIT: %dMB mcode",
            g_stats.dxvk_active.load() ? "DXVK 3.2 Vulkan" : "Native DX9",
            g_cfg.enable_state_cache ? "ON" : "OFF",
            g_topo.pCorePhysicalCount, g_topo.eCoreCount,
            g_stats.threadpool_threads.load(),
            g_cfg.luajit_maxmcode_kb / 1024);
    }

    if (!g_cfg.log_stats) return;
    double elapsed = (double)(now.QuadPart - g_lastReportQpc.QuadPart) / (double)g_qpcFreq.QuadPart;
    if (elapsed >= (double)std::max(g_cfg.stats_interval_sec, 2)) {
        uint64_t dFrames   = frames - g_prevFrames;
        uint64_t curDraws  = g_stats.draw_calls.load(std::memory_order_relaxed);
        uint64_t curStTot  = g_stats.state_calls_total.load(std::memory_order_relaxed);
        uint64_t curStFilt = g_stats.state_calls_filtered.load(std::memory_order_relaxed);

        uint64_t dDraws  = curDraws  - g_prevDrawCalls;
        uint64_t dStTot  = curStTot  - g_prevStateTotal;
        uint64_t dStFilt = curStFilt - g_prevStateFiltered;

        double fps = dFrames / elapsed;
        double avgMs = (dFrames > 0) ? (elapsed * 1000.0 / dFrames) : 0.0;
        double drawsPerFrame = (dFrames > 0) ? ((double)dDraws / dFrames) : 0.0;
        double savedPct = (dStTot > 0) ? (100.0 * (double)dStFilt / (double)dStTot) : 0.0;

        TurboLog("STATS | FPS: %.1f (avg %.2fms, peak %.2fms) | DrawCalls/f: %.0f | StateCalls filtered: %llu/%llu (%.1f%%) | LuaJIT states: %llu",
                 fps, avgMs, g_worstFrameMs, drawsPerFrame,
                 (unsigned long long)dStFilt, (unsigned long long)dStTot, savedPct,
                 (unsigned long long)g_stats.luajit_states_patched.load(std::memory_order_relaxed));

        g_prevFrames        = frames;
        g_prevDrawCalls     = curDraws;
        g_prevStateTotal    = curStTot;
        g_prevStateFiltered = curStFilt;
        g_worstFrameMs      = 0.0;
        g_lastReportQpc     = now;
    }
}

void EnginePatch_Shutdown() {
    g_running.store(false, std::memory_order_release);
    WorkshopTurbo_Shutdown();
    if (g_watcherThread) {
        WaitForSingleObject(g_watcherThread, 500);
        CloseHandle(g_watcherThread);
        g_watcherThread = nullptr;
    }
    if (g_cfg.timer_resolution_05ms) {
        timeEndPeriod(1);
    }
    TurboLog("GModTurbo shutdown complete.");
}
