#include "config.h"
#include "console.h"
#include "frame_profile.h"
#include "gc_pacing.h"
#include "read_ahead.h"
#include "fastboot_v4.h"
#include "asset_crc.h"
#include "lua_ahead.h"
#include "lua_stage.h"
#include "material_commands.h"
#include "material_files.h"
#include "spawn_clock.h"
#include <tlhelp32.h>
#include <mmsystem.h>
#include <vector>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <algorithm>
#include <mutex>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <cwchar>

// ---------------------------------------------------------------------------
// FastBoot v2: Runtime ICommandLine Injection + Zero-Contention E-Core Prewarmer
// ---------------------------------------------------------------------------
static std::atomic<bool> g_prewarmStarted{false};
static std::atomic<bool> g_inGameClientActive{false};
static std::atomic<bool> g_cmdLineInjected{false};

using FnTier0CommandLine = void* (*)();
using FnCmdFindParm      = int   (*)(void* self, const char* psz);
using FnCmdAppendParm    = void  (*)(void* self, const char* psz, const char* pszValues);

void FastBoot_InjectCommandLine() {
    if (g_cmdLineInjected.exchange(true)) return;
    HMODULE hTier0 = GetModuleHandleA("tier0.dll");
    if (!hTier0) return;
    bool usedTier0Cmd = false;
    auto fnCmdLine = reinterpret_cast<FnTier0CommandLine>(GetProcAddress(hTier0, "CommandLine"));
    if (!fnCmdLine) {
        fnCmdLine = reinterpret_cast<FnTier0CommandLine>(GetProcAddress(hTier0, "CommandLine_Tier0"));
        usedTier0Cmd = (fnCmdLine != nullptr);
    }
    if (!fnCmdLine) return;
    void* pCmd = fnCmdLine();
    if (!pCmd) return;
    void** vt = *reinterpret_cast<void***>(pCmd);
    if (!vt || !vt[5] || !vt[6] || !vt[10] || !vt[11]) return;

    // Public win64 tier0.dll exports CommandLine_Tier0 with CCommandLine vt[5]=AppendParm, vt[10]=FindParm
    // (where vt[11] is GetParm starting with `85 D2` = `test edx, edx`).
    // x86-64 beta exports CommandLine with vt[6]=AppendParm, vt[11]=FindParm.
    const auto* vt11Bytes = reinterpret_cast<const uint8_t*>(vt[11]);
    bool isShift5 = usedTier0Cmd || (vt11Bytes && vt11Bytes[0] == 0x85 && vt11Bytes[1] == 0xD2);
    auto fnFind   = reinterpret_cast<FnCmdFindParm>(vt[isShift5 ? 10 : 11]);
    auto fnAppend = reinterpret_cast<FnCmdAppendParm>(vt[isShift5 ? 5 : 6]);

    static const char* kFastFlags[] = {
        "-novid",
        "-nohltv",
        "-nopreload",
        "-nopreloadmodels",
        "-nopreloadsounds",
        "-nojoy",
        "-nosteamcontroller",
        "-nocrashdialog",
        "-noipx",
    };

    int added = 0;
    std::string addedList;
    for (const char* flag : kFastFlags) {
        if (fnFind(pCmd, flag) == 0) {
            fnAppend(pCmd, flag, nullptr);
            if (!addedList.empty()) addedList += ' ';
            addedList += flag;
            ++added;
        }
    }

    // FastBoot v3: skip scanning garrysmod/addons/ folder at boot (server Workshop GMAs remain 100% intact!)
    if (g_cfg.enable_skip_startup_workshop && fnFind(pCmd, "-noaddons") == 0) {
        fnAppend(pCmd, "-noaddons", nullptr);
        if (!addedList.empty()) addedList += ' ';
        addedList += "-noaddons";
        ++added;
    }

    // Borderless Fullscreen (native monitor resolution, zero black-screen exclusive mode switch & instant Alt-Tab):
    // Only inject if user didn't explicitly pass -fullscreen / -windowed / -sw in Steam Launch Options.
    if (g_cfg.enable_borderless_fullscreen &&
        fnFind(pCmd, "-fullscreen") == 0 &&
        fnFind(pCmd, "-full") == 0) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        DWORD natW = 0, natH = 0;
        if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) &&
            dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480) {
            natW = dm.dmPelsWidth;
            natH = dm.dmPelsHeight;
        }
        if (fnFind(pCmd, "-windowed") == 0 && fnFind(pCmd, "-sw") == 0 && fnFind(pCmd, "-startwindowed") == 0) {
            fnAppend(pCmd, "-windowed", nullptr);
            if (!addedList.empty()) addedList += ' ';
            addedList += "-windowed";
            ++added;
        }
        if (fnFind(pCmd, "-noborder") == 0) {
            fnAppend(pCmd, "-noborder", nullptr);
            if (!addedList.empty()) addedList += ' ';
            addedList += "-noborder";
            ++added;
        }
        if (natW > 0 && natH > 0 && fnFind(pCmd, "-w") == 0 && fnFind(pCmd, "-width") == 0 &&
            fnFind(pCmd, "-h") == 0 && fnFind(pCmd, "-height") == 0) {
            char wBuf[16], hBuf[16];
            snprintf(wBuf, sizeof(wBuf), "%lu", static_cast<unsigned long>(natW));
            snprintf(hBuf, sizeof(hBuf), "%lu", static_cast<unsigned long>(natH));
            fnAppend(pCmd, "-w", wBuf);
            fnAppend(pCmd, "-h", hBuf);
            addedList += " -w "; addedList += wBuf;
            addedList += " -h "; addedList += hBuf;
            added += 2;
        }
    }

    if (added > 0) {
        TurboLog("FastBoot v2: Injected %d startup flags into tier0 CommandLine(): %s", added, addedList.c_str());
    }
}

static DWORD_PTR g_prewarmECoreMask = 0;

void FastBoot_StartPrewarmAsync() {
    if (g_prewarmStarted.exchange(true)) return;

    DWORD_PTR eMask = g_prewarmECoreMask;
    const bool v4=g_cfg.fastboot_v4;
    boot4::recording=v4;
    std::thread([eMask,v4]() {
        try {
        LARGE_INTEGER freq{}, t0{}, t1{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);

        // g_moduleDir is "<GarrysMod>\bin\win64"
        std::wstring win64Dir(g_moduleDir);
        std::wstring rootDir = win64Dir;
        for (int i = 0; i < 2; ++i) {
            size_t pos = rootDir.find_last_of(L"\\/");
            if (pos != std::wstring::npos) rootDir.resize(pos);
        }
        // steamapps\common\GarrysMod -> steamapps
        std::wstring steamAppsDir = rootDir;
        for (int i = 0; i < 2; ++i) {
            size_t pos = steamAppsDir.find_last_of(L"\\/");
            if (pos != std::wstring::npos) steamAppsDir.resize(pos);
        }

        auto jobs=ahead::bootPlan(rootDir);
        unsigned workers=6;
        uint64_t fontBytes=0;
        if (v4) {
            SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
            if (eMask) SetThreadAffinityMask(GetCurrentThread(),eMask);
            boot4::Plan plan(rootDir);
            LARGE_INTEGER begin{},end{};
            QueryPerformanceCounter(&begin);
            plan.list("resource/",L"*.ttf");
            plan.list("resource/fonts/",L"*.ttf");
            plan.list("resource/fonts/",L"*.otf");
            ahead::Reader reader;
            auto active=[] {return boot4::recording.load() && !FastJoin_IsInProgress();};
            for (auto& f:plan.jobs) fontBytes+=reader.read(f.path,0,f.bytes,active);
            QueryPerformanceCounter(&end);
            const double latency=1000.*(end.QuadPart-begin.QuadPart)/freq.QuadPart;
            workers=boot4::parallelism(latency,std::thread::hardware_concurrency());
            const auto fonts=plan.jobs.size();
            plan.jobs.clear();
            plan.load(win64Dir);
            const auto learned=plan.jobs.size();
            plan.list("resource/",L"*.res");
            plan.list("resource/localization/en/",L"*.properties");
            const auto loose=plan.jobs.size();
            // Cluster adjacent archive reads after the early binary headers.
            size_t entries=0;
            if (boot4::plain(plan.base))
                entries+=boot4::archiveJobs(plan.base+L"\\garrysmod",plan.packed,plan.jobs,plan.remaining);
            if (boot4::plain(rootDir+L"\\sourceengine"))
                for (auto stem:{L"hl2_misc",L"hl2_textures",L"content_hl2",L"content_cstrike"})
                    entries+=boot4::archiveJobs(rootDir+L"\\sourceengine\\"+stem,plan.packed,plan.jobs,plan.remaining);
            auto tail=std::find_if(jobs.begin(),jobs.end(),[](auto& job){return job.offset>0;});
            jobs.insert(tail,plan.jobs.begin(),plan.jobs.end());
            TurboLog("FastBoot v4 | fonts=%zu (%.1f ms) history=%zu loose=%zu packed=%zu spans=%zu workers=%u",
                     fonts,latency,learned,loose,entries,plan.jobs.size()-loose,workers);
        }
        std::atomic<size_t> nextIdx{0};
        std::atomic<uint64_t> totalBytes{fontBytes};
        const int kWorkers=ahead::workers(workers,[&]() {
            SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
            if (eMask) SetThreadAffinityMask(GetCurrentThread(),eMask);
            ahead::Reader reader;
            auto active=[v4] { return (!v4 || boot4::recording.load()) && !FastJoin_IsInProgress(); };
            while (active()) {
                size_t i=nextIdx.fetch_add(1,std::memory_order_relaxed);
                if (i>=jobs.size()) break;
                const auto& job=jobs[i];
                totalBytes.fetch_add(reader.prefetch(job.path,job.offset,job.bytes,active),std::memory_order_relaxed);
            }
        });

        QueryPerformanceCounter(&t1);
        double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
        uint64_t mb = totalBytes.load() / (1024 * 1024);
        g_stats.prewarmed_mb.store(mb, std::memory_order_relaxed);
        g_stats.prewarm_ms.store(ms, std::memory_order_relaxed);
        TurboLog("FastBoot | requested %llu MiB of CEF, modules, VPKs and menu files in %.0f ms (%d threads, SkipBootWS=%d)",
                 (unsigned long long)mb, ms, kWorkers, g_cfg.enable_skip_startup_workshop ? 1 : 0);

        // Wave 2 (IDLE priority, only if user actually mounts local Workshop GMAs at boot):
        if (!g_cfg.enable_skip_startup_workshop) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
            if (eMask != 0) SetThreadAffinityMask(GetCurrentThread(), eMask);
            ahead::Reader headerReader;
            uint32_t gmaCount = 0;
            std::wstring wsDir = steamAppsDir + L"\\workshop\\content\\4000";
            WIN32_FIND_DATAW fd{};
            HANDLE hFind = FindFirstFileW((wsDir + L"\\*").c_str(), &fd);
            if (hFind != INVALID_HANDLE_VALUE) {
                do {
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
                    std::wstring sub = wsDir + L"\\" + fd.cFileName;
                    WIN32_FIND_DATAW fd2{};
                    HANDLE h2 = FindFirstFileW((sub + L"\\*").c_str(), &fd2);
                    if (h2 != INVALID_HANDLE_VALUE) {
                        do {
                            if (fd2.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                            const wchar_t* dot = wcsrchr(fd2.cFileName, L'.');
                            if (dot && (_wcsicmp(dot, L".gma") == 0 || _wcsicmp(dot, L".bin") == 0)) {
                                headerReader.read(sub + L"\\" + fd2.cFileName,0,65536,[] {return !FastJoin_IsInProgress();});
                                ++gmaCount;
                                break;
                            }
                        } while (FindNextFileW(h2, &fd2));
                        FindClose(h2);
                    }
                } while (FindNextFileW(hFind, &fd));
                FindClose(hFind);
            }
            TurboLog("FastBoot v3: Wave-2 IDLE pre-warmed %u local Workshop GMA headers.", gmaCount);
        }
        } catch (...) { TurboLog("FastBoot | prefetch unavailable"); }
    }).detach();
}

// ---------------------------------------------------------------------------
// FastBoot v3: STEAMUGC_INTERFACE_VERSION021 Startup Subscription Skip Hook
//   Verified on GMod x64 menusystem.dll (0x4d876 / 0x4d8b7):
//     vt[74] (+0x250): uint32_t GetNumSubscribedItems(bool bIncludeLocallyDisabled)
//     vt[75] (+0x258): uint32_t GetSubscribedItems(uint64_t* out, uint32_t max, bool bIncludeLocallyDisabled)
//   Skips mounting hundreds of local Workshop GMAs at startup while keeping
//   CServerAddons::MountAll() (vt[76..79]) 100% functional for all multiplayer servers!
// ---------------------------------------------------------------------------
using FnSteamGetHUser      = int32_t  (*)();
using FnSteamFindUI        = void*    (*)(int32_t hUser, const char* version);
using FnUGC_GetNumSub      = uint32_t (*)(void* ugc, bool bIncludeLocallyDisabled);
using FnUGC_GetSubItems    = uint32_t (*)(void* ugc, uint64_t* pvecPublishedFileID, uint32_t cMaxEntries, bool bIncludeLocallyDisabled);

static FnUGC_GetNumSub    g_origUgcGetNumSub   = nullptr;
static FnUGC_GetSubItems  g_origUgcGetSubItems = nullptr;
static std::atomic<bool>  g_ugcBootHooked{false};
// The Steam interface survives reconnects. Only suppress the startup scan.
static std::atomic<bool> g_startupScanOver{false};
static bool SkipStartupScan() {
    return !g_startupScanOver.load(std::memory_order_acquire) && g_cfg.enable_skip_startup_workshop;
}
static std::mutex         g_ugcBootMtx;

static uint32_t Hook_UGC_GetNumSubscribedItems(void* ugc, bool bIncludeLocallyDisabled) {
    uint32_t realCount = g_origUgcGetNumSub(ugc, bIncludeLocallyDisabled);
    if (SkipStartupScan()) {
        if (realCount > 0) {
            uint32_t prev = g_stats.fastboot_addons_skipped.exchange(realCount, std::memory_order_relaxed);
            if (prev == 0) {
                TurboLog("FastBoot v3: Skipped mounting %u local Workshop subscriptions at startup (server Workshop 100%% active!).", realCount);
            }
        }
        return 0;
    }
    return realCount;
}

static uint32_t Hook_UGC_GetSubscribedItems(void* ugc, uint64_t* pvecPublishedFileID, uint32_t cMaxEntries, bool bIncludeLocallyDisabled) {
    if (SkipStartupScan()) {
        return 0;
    }
    return g_origUgcGetSubItems(ugc, pvecPublishedFileID, cMaxEntries, bIncludeLocallyDisabled);
}

static void FastBoot_TryHookStartupWorkshop() {
    if (!g_cfg.enable_skip_startup_workshop || g_ugcBootHooked.load(std::memory_order_acquire)) return;
    HMODULE hSteam = GetModuleHandleA("steam_api64.dll");
    if (!hSteam) return;
    auto fnGetUser = reinterpret_cast<FnSteamGetHUser>(GetProcAddress(hSteam, "SteamAPI_GetHSteamUser"));
    auto fnFindUI  = reinterpret_cast<FnSteamFindUI>(GetProcAddress(hSteam, "SteamInternal_FindOrCreateUserInterface"));
    if (!fnGetUser || !fnFindUI) return;
    int32_t hUser = fnGetUser();
    if (hUser == 0) return;

    std::lock_guard<std::mutex> lk(g_ugcBootMtx);
    if (g_ugcBootHooked.load(std::memory_order_relaxed)) return;

    void* pUgc = fnFindUI(hUser, "STEAMUGC_INTERFACE_VERSION021");
    if (!pUgc) return;
    void** vt = *reinterpret_cast<void***>(pUgc);
    if (!vt || !vt[74] || !vt[75]) return;

    DWORD oldProt = 0;
    if (VirtualProtect(&vt[74], sizeof(void*) * 2, PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origUgcGetNumSub   = reinterpret_cast<FnUGC_GetNumSub>(vt[74]);
        g_origUgcGetSubItems = reinterpret_cast<FnUGC_GetSubItems>(vt[75]);
        vt[74] = reinterpret_cast<void*>(&Hook_UGC_GetNumSubscribedItems);
        vt[75] = reinterpret_cast<void*>(&Hook_UGC_GetSubscribedItems);
        VirtualProtect(&vt[74], sizeof(void*) * 2, oldProt, &oldProt);
        g_ugcBootHooked.store(true, std::memory_order_release);
        TurboLog("FastBoot v3: Hooked STEAMUGC_INTERFACE_VERSION021 vt[74]/vt[75] (Lazy Startup Workshop Skip armed before menusystem!).");
    }
}

// ---------------------------------------------------------------------------
// NT / Win32 Undocumented Helpers
// ---------------------------------------------------------------------------
using FnNtSetTimerResolution = LONG (NTAPI*)(ULONG DesiredResolution, BOOLEAN SetResolution, PULONG CurrentResolution);
using FnNtQueryInfoThread    = LONG (NTAPI*)(HANDLE ThreadHandle, ULONG ThreadInfoClass, PVOID ThreadInfo, ULONG ThreadInfoLen, PULONG ReturnLen);
static constexpr ULONG kThreadQuerySetWin32StartAddress = 9;

// ---------------------------------------------------------------------------
// Universal CPU Topology (Hybrid P/E-Cores AND Homogeneous AMD/Intel CPUs)
//   - Tier A (>= 6 fast/physical cores): Exclusive Core 0 (Main), Core 1 (Render),
//     Cores 2..N-1 (Workers/Hi-Z/DXVK), E-cores or Cores 2..N-1 (CEF/BG).
//   - Tier B (4..5 physical cores): Core 0 isolated for Main (hard-pin if >=8 logical),
//     Cores 1..N-1 for Render/Workers/2-thread Hi-Z.
//   - Tier C (<= 3 physical cores, weak CPUs): No hard affinity pins (OS balanced),
//     ideal-processor hints only, single-threaded Hi-Z so cores are never oversubscribed.
// ---------------------------------------------------------------------------
struct CpuTopology {
    DWORD_PTR pCoreMask       = 0;
    DWORD_PTR mainCoreMask    = 0;
    DWORD_PTR renderCoreMask  = 0;
    DWORD_PTR workerPCoreMask = 0;
    DWORD_PTR bgMask          = 0;
    DWORD_PTR eCoreMask       = 0;
    DWORD_PTR allMask         = 0;
    uint32_t  pCorePhysicalCount = 0;
    uint32_t  pCoreLogicalCount  = 0;
    uint32_t  eCoreCount         = 0;
    uint32_t  totalLogical       = 0;
    uint32_t  hizWorkerCount     = 0;
    uint8_t   pCorePrimaryCpus[64] = {};
    DWORD_PTR pCoreFullMasks[64]   = {};
    bool      isHybrid           = false;
    bool      hasAVX2            = false;
};

static CpuTopology g_topo;
static DWORD       g_mainThreadId   = 0;
static std::atomic<DWORD> g_renderThreadId{0};
static std::atomic<bool>  g_running{false};
static HANDLE      g_watcherThread  = nullptr;
static bool        g_bannerPrinted  = false;

static LARGE_INTEGER g_qpcFreq{};

static bool DetectAVX2Support() {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));
    if (eax < 7) return false;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    if ((ecx & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28))) return false;
    uint32_t xcr0Lo = 0, xcr0Hi = 0;
    __asm__ volatile("xgetbv" : "=a"(xcr0Lo), "=d"(xcr0Hi) : "c"(0));
    if ((xcr0Lo & 0x6u) != 0x6u) return false;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));
    return (ebx & (1u << 5)) != 0;
}

// Disable Windows 11 EcoQoS / Power Throttling dynamically (safe on Win7/10/11)
static void DisableProcessPowerThrottling() {
    struct ProcPowerThrottleState { ULONG Version; ULONG ControlMask; ULONG StateMask; };
    using FnSetProcInfo = BOOL (WINAPI*)(HANDLE, int, LPVOID, DWORD);
    auto fn = reinterpret_cast<FnSetProcInfo>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation"));
    if (fn) {
        ProcPowerThrottleState st{ 1, 1 /*EXECUTION_SPEED*/, 0 };
        fn(GetCurrentProcess(), 4 /*ProcessPowerThrottling*/, &st, sizeof(st));
    }
}

static void DisableThreadPowerThrottling(HANDLE hThread) {
    struct ThreadPowerThrottleState { ULONG Version; ULONG ControlMask; ULONG StateMask; };
    using FnSetThrInfo = BOOL (WINAPI*)(HANDLE, int, LPVOID, DWORD);
    auto fn = reinterpret_cast<FnSetThrInfo>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadInformation"));
    if (fn) {
        ThreadPowerThrottleState st{ 1, 1 /*EXECUTION_SPEED*/, 0 };
        fn(hThread, 3 /*ThreadPowerThrottling*/, &st, sizeof(st));
    }
}

// Register calling thread with Windows MMCSS "Games" scheduler profile (dynamically loads avrt.dll)
static void BoostCurrentThreadMmcss(int avrtPrio, const char* label) {
    using FnAvSetChars = HANDLE (WINAPI*)(LPCWSTR, LPDWORD);
    using FnAvSetPrio  = BOOL   (WINAPI*)(HANDLE, int);
    static HMODULE hAvrt = LoadLibraryA("avrt.dll");
    if (!hAvrt) return;
    static auto fnChars = reinterpret_cast<FnAvSetChars>(GetProcAddress(hAvrt, "AvSetMmThreadCharacteristicsW"));
    static auto fnPrio  = reinterpret_cast<FnAvSetPrio>(GetProcAddress(hAvrt, "AvSetMmThreadPriority"));
    if (!fnChars) return;
    DWORD taskIdx = 0;
    HANDLE hTask = fnChars(L"Games", &taskIdx);
    if (hTask) {
        if (fnPrio) fnPrio(hTask, avrtPrio);
        TurboLog("MMCSS: Registered %s with Windows 'Games' profile (prio=%d, taskIdx=%lu).", label, avrtPrio, taskIdx);
    }
}

static void DetectCpuTopology() {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len == 0) return;

    std::vector<uint8_t> buf(len);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
        reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) {
        return;
    }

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
                    g_topo.pCoreFullMasks[g_topo.pCorePhysicalCount]   = mask;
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

    g_topo.hasAVX2 = DetectAVX2Support();

    // Universal scheduling tier selection (works cleanly on Hybrid Intel, AMD Ryzen, old 4-core & weak 2-core CPUs!)
    if (g_topo.pCorePhysicalCount >= 6 && g_topo.pCoreFullMasks[0] != 0 && g_topo.pCoreFullMasks[1] != 0) {
        // Tier A (6+ fast/physical cores): Exclusive Core 0 (Main) + Core 1 (Render) + Cores 2..N-1 (Workers/Hi-Z)
        g_topo.mainCoreMask    = DWORD_PTR(1) << g_topo.pCorePrimaryCpus[0];
        g_topo.renderCoreMask  = DWORD_PTR(1) << g_topo.pCorePrimaryCpus[1];
        DWORD_PTR rest         = g_topo.pCoreMask & ~g_topo.pCoreFullMasks[0] & ~g_topo.pCoreFullMasks[1];
        g_topo.workerPCoreMask = rest ? rest : g_topo.pCoreMask;
        g_topo.bgMask          = g_topo.eCoreMask ? g_topo.eCoreMask : g_topo.workerPCoreMask;
        g_topo.hizWorkerCount  = std::min<uint32_t>(4u, g_topo.pCorePhysicalCount - 2u);
    } else if (g_topo.pCorePhysicalCount >= 4 && g_topo.pCoreFullMasks[0] != 0) {
        // Tier B (4..5 physical cores): Isolate Core 0 for Main (hard-pin if >=8 logical threads), Cores 1..N-1 for Workers/2-thr Hi-Z
        DWORD_PTR nonCore0     = g_topo.pCoreMask & ~g_topo.pCoreFullMasks[0];
        g_topo.mainCoreMask    = (g_topo.pCoreLogicalCount >= 8) ? (DWORD_PTR(1) << g_topo.pCorePrimaryCpus[0]) : g_topo.pCoreMask;
        g_topo.renderCoreMask  = nonCore0 ? nonCore0 : g_topo.pCoreMask;
        g_topo.workerPCoreMask = nonCore0 ? nonCore0 : g_topo.pCoreMask;
        g_topo.bgMask          = g_topo.eCoreMask ? g_topo.eCoreMask : g_topo.workerPCoreMask;
        g_topo.hizWorkerCount  = 2u;
    } else {
        // Tier C (<= 3 physical cores / weak CPUs): No hard affinity pins (OS balanced), single-threaded Hi-Z
        g_topo.mainCoreMask    = g_topo.pCoreMask;
        g_topo.renderCoreMask  = g_topo.pCoreMask;
        g_topo.workerPCoreMask = g_topo.pCoreMask;
        g_topo.bgMask          = g_topo.eCoreMask ? g_topo.eCoreMask : g_topo.allMask;
        g_topo.hizWorkerCount  = 0u;
    }

    TurboLog("CPU Topology v6.0: hybrid=%d AVX2=%d | FastCores=%u (%u logical) E-cores=%u total=%u | Main=0x%llX Render=0x%llX Workers=0x%llX BG=0x%llX HiZWorkers=%u",
             g_topo.isHybrid ? 1 : 0, g_topo.hasAVX2 ? 1 : 0,
             g_topo.pCorePhysicalCount, g_topo.pCoreLogicalCount, g_topo.eCoreCount, g_topo.totalLogical,
             (unsigned long long)g_topo.mainCoreMask, (unsigned long long)g_topo.renderCoreMask,
             (unsigned long long)g_topo.workerPCoreMask, (unsigned long long)g_topo.bgMask,
             g_topo.hizWorkerCount);
}

static void PinThreadToPCores(DWORD tid, int priority, uint32_t idealCoreSlot) {
    if (!g_cfg.enable_hybrid_affinity || g_topo.pCoreMask == 0) return;
    HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h) return;
    DisableThreadPowerThrottling(h);
    DWORD_PTR mask = g_topo.pCoreMask;
    if (idealCoreSlot == 0 && g_topo.mainCoreMask != 0)        mask = g_topo.mainCoreMask;
    else if (idealCoreSlot == 1 && g_topo.renderCoreMask != 0) mask = g_topo.renderCoreMask;
    SetThreadAffinityMask(h, mask);
    if (g_topo.pCorePhysicalCount > 0) {
        DWORD ideal = g_topo.pCorePrimaryCpus[idealCoreSlot % g_topo.pCorePhysicalCount];
        SetThreadIdealProcessor(h, ideal);
    }
    SetThreadPriority(h, priority);
    CloseHandle(h);
}

DWORD_PTR EnginePatch_GetHiZWorkerMask() {
    if (!g_cfg.enable_hybrid_affinity || !g_cfg.pin_visibility_workers) return 0;
    return g_topo.workerPCoreMask ? g_topo.workerPCoreMask : g_topo.allMask;
}
DWORD_PTR EnginePatch_GetBgMask()         { return g_topo.bgMask ? g_topo.bgMask : g_topo.allMask; }
uint32_t  EnginePatch_GetHiZWorkerCount() { return g_topo.hizWorkerCount; }
bool      EnginePatch_HasAVX2()           { return g_topo.hasAVX2; }

// ---------------------------------------------------------------------------
// Module Helper & Wildcard Signature Scanner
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

static void RefreshThreadPoolCount() {
    HMODULE hVstd = GetModuleHandleA("vstdlib.dll");
    if (!hVstd) return;
    auto** ppPool = reinterpret_cast<void**>(GetProcAddress(hVstd, "g_pThreadPool"));
    if (ppPool && *ppPool) {
        void* pool = *ppPool;
        void** vt = *reinterpret_cast<void***>(pool);
        auto fnNumThreads = reinterpret_cast<FnIThreadPool_NumThreads>(vt[7]);
        int n = fnNumThreads(pool);
        if (n >= 0 && n <= 128) {
            g_stats.threadpool_threads.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
        }
    }
}

static void PatchGlobalThreadPool() {
    if (!g_cfg.enable_threadpool_unlock) return;

    HMODULE hVstd = GetModuleHandleA("vstdlib.dll");
    if (!hVstd) {
        TurboLog("ThreadPool: vstdlib.dll not loaded yet.");
        return;
    }

    // Patch 1: CGlobalThreadPool::Start hardcoded 4-thread max cap
    static const int16_t kCap4Pattern[] = {
        0x45, 0x85, -1,
        0x78, 0x07,
        0x44, 0x89, -1, 0x24, 0x20,
        0xEB, 0x08,
        0xC7, 0x44, 0x24, 0x24, 0x04, 0x00, 0x00, 0x00
    };

    uint32_t targetThreads = 6;
    if (g_cfg.threadpool_max_threads > 0) {
        targetThreads = static_cast<uint32_t>(std::clamp(g_cfg.threadpool_max_threads, 4, 16));
    } else if (g_topo.pCorePhysicalCount >= 4) {
        // 4+ physical cores: full parallel bone-setup headroom on workerPCoreMask (off Core 0!)
        targetThreads = std::clamp(g_topo.pCorePhysicalCount + 2u, 6u, 12u);
    } else {
        // Weak 2-3 core CPUs: match logical threads (min 4) so we never oversubscribe!
        targetThreads = std::clamp(g_topo.totalLogical, 4u, 6u);
    }

    uint8_t* hit4 = FindPatternInModule(hVstd, kCap4Pattern, sizeof(kCap4Pattern) / sizeof(kCap4Pattern[0]));
    if (hit4) {
        uint8_t* immPtr = hit4 + 16;
        DWORD oldProt = 0;
        if (VirtualProtect(immPtr, sizeof(uint32_t), PAGE_EXECUTE_READWRITE, &oldProt)) {
            *reinterpret_cast<uint32_t*>(immPtr) = targetThreads;
            VirtualProtect(immPtr, sizeof(uint32_t), oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), immPtr, sizeof(uint32_t));
            TurboLog("ThreadPool: Patched CGlobalThreadPool::Start cap 4 -> %u at %p", targetThreads, immPtr);
        }
    }

    // Patch 2: CThreadPool::Start hidden 3-thread clamp ("Defaulting to limit of 3 worker threads"):
    //   x86-64 beta: 83 C5 FE 83 FD 03 7E 12  (add ebp,-2; cmp ebp,3; jle +0x12)
    //   public win64: 8D 68 FF 83 FD 03 7E 12  (lea ebp,[rax-1]; cmp ebp,3; jle +0x12)
    static const int16_t kCap3Pattern[] = {
        0x83, 0xC5, 0xFE,
        0x83, 0xFD, 0x03,
        0x7E, 0x12
    };
    static const int16_t kCap3PatternPub[] = {
        0x8D, 0x68, 0xFF,
        0x83, 0xFD, 0x03,
        0x7E, 0x12
    };
    uint8_t* hit3 = FindPatternInModule(hVstd, kCap3Pattern, sizeof(kCap3Pattern) / sizeof(kCap3Pattern[0]));
    if (!hit3) {
        hit3 = FindPatternInModule(hVstd, kCap3PatternPub, sizeof(kCap3PatternPub) / sizeof(kCap3PatternPub[0]));
    }
    if (hit3) {
        uint8_t* jlePtr = hit3 + 6;
        DWORD oldProt = 0;
        if (VirtualProtect(jlePtr, 1, PAGE_EXECUTE_READWRITE, &oldProt)) {
            *jlePtr = 0xEB; // jle -> jmp (skips clamp to 3)
            VirtualProtect(jlePtr, 1, oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), jlePtr, 1);
            TurboLog("ThreadPool: Bypassed CThreadPool::Start hidden 3-thread clamp at %p (real cap=%u)", jlePtr, targetThreads);
        }
    }

    RefreshThreadPoolCount();
    TurboLog("ThreadPool: initial NumThreads()=%u", g_stats.threadpool_threads.load());
}

// ---------------------------------------------------------------------------
// 2. VEngineCvar007 / 004 Native ConVar Enforcer (MUST run on Main Thread!)
// ---------------------------------------------------------------------------
using FnCreateInterface = void* (*)(const char* name, int* returnCode);
using FnICvar_FindVar   = void* (*)(void* icvar, const char* name);
using FnConVar_GetFloat = float (*)(void* convar);
using FnConVar_GetInt   = int   (*)(void* convar);
using FnConVar_SetStr   = void  (*)(void* convar, const char* val);
using FnConVar_SetFloat = void  (*)(void* convar, float val);
using FnConVar_SetInt   = void  (*)(void* convar, int val);

static void SetConVarInt(void* icvar, FnICvar_FindVar fnFindVar, bool isCvar007, const char* name, int value, int& appliedCount) {
    void* cv = fnFindVar(icvar, name);
    if (!cv) return;
    void* parent = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(cv) + 0x38);
    if (parent) cv = parent;

    void** vt = *reinterpret_cast<void***>(cv);
    int curVal = 0;
    if (isCvar007) {
        curVal = reinterpret_cast<FnConVar_GetInt>(vt[13])(cv);
        if (curVal == value) return;
        reinterpret_cast<FnConVar_SetInt>(vt[16])(cv, value);
    } else {
        curVal = *reinterpret_cast<int*>(reinterpret_cast<uintptr_t>(cv) + 0x58);
        if (curVal == value) return;
        reinterpret_cast<FnConVar_SetInt>(vt[12])(cv, value);
    }
    ++appliedCount;
    TurboLog("CVar: %s %d -> %d", name, curVal, value);
}

static bool GetConVarIntValue(void* icvar, FnICvar_FindVar fnFindVar, bool isCvar007, const char* name, int& out) {
    void* cv = fnFindVar(icvar, name);
    if (!cv) return false;
    void* parent = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(cv) + 0x38);
    if (parent) cv = parent;
    void** vt = *reinterpret_cast<void***>(cv);
    out = isCvar007 ? reinterpret_cast<FnConVar_GetInt>(vt[13])(cv)
                    : *reinterpret_cast<int*>(reinterpret_cast<uintptr_t>(cv) + 0x58);
    return true;
}

static void SetConVarFloat(void* icvar, FnICvar_FindVar fnFindVar, bool isCvar007, const char* name, float value, int& appliedCount) {
    void* cv = fnFindVar(icvar, name);
    if (!cv) return;
    void* parent = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(cv) + 0x38);
    if (parent) cv = parent;

    void** vt = *reinterpret_cast<void***>(cv);
    float curVal = 0.0f;
    if (isCvar007) {
        curVal = reinterpret_cast<FnConVar_GetFloat>(vt[12])(cv);
        if (std::fabs(curVal - value) < 0.0005f) return;
        reinterpret_cast<FnConVar_SetFloat>(vt[15])(cv, value);
    } else {
        // VEngineCvar004 ConVar: m_fValue at +0x54, SetValue(float) at vt[11]
        curVal = *reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(cv) + 0x54);
        if (std::fabs(curVal - value) < 0.0005f) return;
        reinterpret_cast<FnConVar_SetFloat>(vt[11])(cv, value);
    }
    ++appliedCount;
    TurboLog("CVar: %s %.3f -> %.3f", name, curVal, value);
}

static void SetConVarString(void* icvar, FnICvar_FindVar fnFindVar, bool isCvar007, const char* name, const char* value, int& appliedCount) {
    if (!value) return;
    void* cv = fnFindVar(icvar, name);
    if (!cv) return;
    void* parent = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(cv) + 0x38);
    if (parent) cv = parent;

    // m_pszString is at +0x48 in Source x64 ConVar
    const char* curStr = *reinterpret_cast<const char**>(reinterpret_cast<uintptr_t>(cv) + 0x48);
    if (curStr && _stricmp(curStr, value) == 0) return;

    char oldCopy[64] = {};
    if (curStr) {
        std::strncpy(oldCopy, curStr, sizeof(oldCopy) - 1);
    }

    void** vt = *reinterpret_cast<void***>(cv);
    // VEngineCvar007 SetValue(const char*) at vt[14], VEngineCvar004 at vt[10]
    reinterpret_cast<FnConVar_SetStr>(vt[isCvar007 ? 14 : 10])(cv, value);
    ++appliedCount;
    TurboLog("CVar: %s '%s' -> '%s'", name, oldCopy, value);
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

    void** vt = *reinterpret_cast<void***>(icvar);
    auto fnFindVar = reinterpret_cast<FnICvar_FindVar>(vt[isCvar007 ? 16 : 12]);

    int applied = 0;

    // 1. Pure zero-visual-loss multicore & rendering pipeline unlocks (ALL presets including Quality):
    // Use Source's own material call queue to keep shader binding, studio
    // draws and resource lifetimes ordered on the engine's render thread.
    //    CRITICAL STABILITY (v6.0.1): NEVER enable r_queued_decals=1 (or r_queued_post_processing=1)!
    //    Source 1 R_DrawDecalsAllImmediate_Queued (CFunctor9<...decal_t**...> on vstdlib worker) races
    //    with Main Thread decal pool eviction -> NULL decal->material deref at engine.dll+0x1361A0!
    //    Explicitly force r_queued_decals=0 to heal configs previously touched by v6.0.0.
    SetConVarInt(icvar, fnFindVar, isCvar007, "gmod_mcore_test",               1, applied);
    const int queue = material::queueMode(g_cfg.queued_materials,
        g_stats.dxvk_active.load(std::memory_order_relaxed), g_topo.pCorePhysicalCount);
    SetConVarInt(icvar, fnFindVar, isCvar007, "mat_queue_mode", queue, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "cl_threaded_bone_setup",        1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "r_threaded_particles",          1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "r_queued_ropes",                1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "r_queued_decals",               0, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "studio_queue_mode",             1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "snd_async_fullyasync",          1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "r_fastzreject",                 1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "r_occlusion",                   1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "mat_software_aa_strength_vgui", 0, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "mat_powersavingsmode",          0, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "mat_forcehardwaresync",         0, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "snd_defer_trace",               1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "sv_parallel_packentities",      1, applied);
    SetConVarInt(icvar, fnFindVar, isCvar007, "sv_parallel_sendsnapshot",      1, applied);

    // 1b. FastBoot & Safe Deferred Asset Streaming:
    //     CRITICAL STABILITY FIX (v4.0.1): NEVER enable mod_load_anims_async / mod_load_mesh_async /
    //     mod_load_vcollide_async / mod_forcedata=0! On GMod x64 DarkRP servers with custom models,
    //     datacache.dll async MDL loading returns NULL studiohwdata_t (engine.dll+0x106958) or invalid
    //     mstudioanim_t offsets in CalcAnimation (client.dll+0x18fd21). Keep stock sync MDL safety while
    //     enabling 100% crash-free overlapped filesystem I/O, 512MB datacache, and cl_forcepreload=0!
    if (g_cfg.enable_async_asset_load) {
        SetConVarInt(icvar, fnFindVar, isCvar007, "cl_forcepreload",             0,   applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "sv_forcepreload",             0,   applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "mod_load_anims_async",        0,   applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "mod_load_mesh_async",         0,   applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "mod_load_vcollide_async",     0,   applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "mod_forcedata",               1,   applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "datacachesize",               512, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "filesystem_use_overlapped_io",1,   applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "filesystem_max_stdio_read",   64,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "filesystem_native",           1,   applied);
    }

    // 1c. v3.4/v3.5/v3.6-EXP FastJoin Connect-to-Spawn & Local World Accelerators
    if (g_cfg.enable_fast_join) {
        // CRITICAL v3.6-EXP breakthrough: mat_forcemanagedtextureintohardware=0 skips ONLY
        // CTextureManager::ForceAllTexturesIntoHardware() (engine/preloadtexture, 3-5s stall!)
        // while keeping 100% of CMaterial::Precache() (m_VertexFormat + shaders -> 0 crashes, 0 ERRORs!).
        SetConVarInt  (icvar, fnFindVar, isCvar007, "mat_forcemanagedtextureintohardware", 0, applied);
        SetConVarInt  (icvar, fnFindVar, isCvar007, "snd_async_minsize",       0,    applied);
        SetConVarInt  (icvar, fnFindVar, isCvar007, "mat_levelflush",          0,    applied);
        SetConVarInt  (icvar, fnFindVar, isCvar007, "r_unloadlightmaps",       0,    applied);
        SetConVarInt  (icvar, fnFindVar, isCvar007, "r_hunkalloclightmaps",    0,    applied);
        SetConVarInt  (icvar, fnFindVar, isCvar007, "engine_no_focus_sleep",   0,    applied);
        SetConVarInt  (icvar, fnFindVar, isCvar007, "cl_allowupload",          0,    applied);
        SetConVarInt  (icvar, fnFindVar, isCvar007, "net_maxfilesize",         64,   applied);
        SetConVarFloat(icvar, fnFindVar, isCvar007, "cl_resend",               2.0f, applied);
        SetConVarFloat(icvar, fnFindVar, isCvar007, "net_maxcleartime",        0.0f, applied);
        if (g_cfg.enable_fast_disconnect) {
            // Prevent heavy synchronous MDLCache->Flush() + double UncacheAllMaterials + GMA unmount stalls on disconnect
            SetConVarInt(icvar, fnFindVar, isCvar007, "gmod_uncache_test",     0,    applied);
            SetConVarInt(icvar, fnFindVar, isCvar007, "gmod_unload_test",      0,    applied);
        }
        if (g_cfg.fastjoin_mode >= 1) {
            // Hyper & Absurd: eliminate 60/30 FPS loading-screen sleeps & synchronous model data touches
            SetConVarInt(icvar, fnFindVar, isCvar007, "fps_max_menu",          0,    applied);
            SetConVarInt(icvar, fnFindVar, isCvar007, "fps_max_nofocus",       0,    applied);
            SetConVarInt(icvar, fnFindVar, isCvar007, "mod_forcetouchdata",    0,    applied);
            SetConVarInt(icvar, fnFindVar, isCvar007, "mod_touchalldata",      0,    applied);
        }
    }
    SetConVarInt(icvar, fnFindVar, isCvar007, "cl_enable_loadingurl", g_cfg.skip_remote_loadingurl ? 0 : 1, applied);
    // Always keep cl_downloadfilter=all (or nosounds if opted in) so client.dll NEVER skips server Workshop addons!
    // (cl_downloadfilter=mapsonly causes client.dll WorkshopDL to skip every non-map addon -> red ERRORs!)
    const char* dlFilter = g_cfg.skip_fastdl_sounds ? "nosounds" : "all";
    SetConVarString(icvar, fnFindVar, isCvar007, "cl_downloadfilter", dlFilter, applied);

    // 2. Preset-specific visual tuning (v4.0.1: NEVER toggle mat_specular/mat_bumpmap/r_rootlod live
    //    inside CLuaInterface::Cycle — they trigger full mid-frame material & MDLCache flushes/stalls!):
    if (g_cfg.preset == TurboPreset::Quality) {
        // Restore stock visuals if user hot-switched from MaxFPS/Extreme -> Quality via F11!
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_shadowrendertotexture", 1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_shadowmaxrendered",     32, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_drawmodeldecals",       1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_teeth",                 1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_eyes",                  1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_flex",                  1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_WaterDrawReflection",   1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_WaterDrawRefraction",   1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_dynamic",               1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_maxdlights",            32, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_worldlights",           4,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_lod",                  -1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_drawdetailprops",       1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "cl_ragdoll_collide",      1,  applied);
        if (!g_cfg.disable_3dsky) {
            SetConVarInt(icvar, fnFindVar, isCvar007, "r_3dsky",             1,  applied);
        }
    } else if (g_cfg.preset == TurboPreset::Balanced) {
        // Trim only the heaviest DarkRP CPU killers (RTT player shadows & model decals), keep water & facials
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_shadowrendertotexture", 0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_shadowmaxrendered",     12, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_drawmodeldecals",       0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_teeth",                 1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_eyes",                  1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_flex",                  1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_WaterDrawReflection",   1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_WaterDrawRefraction",   1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_dynamic",               1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_maxdlights",            16, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_worldlights",           4,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_lod",                  -1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_drawdetailprops",       1,  applied);
        if (!g_cfg.disable_3dsky) {
            SetConVarInt(icvar, fnFindVar, isCvar007, "r_3dsky",             1,  applied);
        }
    } else if (g_cfg.preset == TurboPreset::MaxFPS) {
        // Competitive DarkRP maximum FPS (zero material reload hitch on hot-switch)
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
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_dynamic",               1, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_maxdlights",            4, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_worldlights",           2, applied);
    } else if (g_cfg.preset == TurboPreset::Extreme) {
        // v4.0.1 EXTREME FPS: kills dynamic lightmap uploads, 3D sky, detail props, LODs, shadows -> 0ms hot-switch, max CPU FPS!
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_shadowrendertotexture", 0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_shadowmaxrendered",     0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_drawmodeldecals",       0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_maxmodeldecal",         0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_teeth",                 0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_eyes",                  0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_flex",                  0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_WaterDrawReflection",   0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_WaterDrawRefraction",   0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "cl_ejectbrass",           0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "muzzleflash_light",       0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_dynamic",               0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_maxdlights",            0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_worldlights",           1,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_lod",                   2,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "cl_ragdoll_collide",      0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_decals",                32, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "mp_decals",               32, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_drawdetailprops",       0,  applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_3dsky",                 0,  applied);
    }

    if (g_cfg.disable_3dsky) {
        SetConVarInt(icvar, fnFindVar, isCvar007, "r_3dsky", 0, applied);
    }

    // 2b. v6.1 Frame rate limiter: GMod x64 engine.dll registers fps_max with a default of "150" and does not
    //     archive it to config.cfg, so every launch silently caps the game at 150 FPS (CEngine::Frame burns
    //     ~10% of the main thread in ThreadSleep + Plat_FloatTime spin). Auto mode only lifts that stock cap.
    if (g_cfg.fps_max >= 0) {
        SetConVarInt(icvar, fnFindVar, isCvar007, "fps_max", g_cfg.fps_max, applied);
    } else if (g_cfg.fps_max == -1) {
        int curFpsMax = 0;
        if (GetConVarIntValue(icvar, fnFindVar, isCvar007, "fps_max", curFpsMax) && curFpsMax == 150) {
            SetConVarInt(icvar, fnFindVar, isCvar007, "fps_max", 0, applied);
        }
    }

    // 3. Optimize Source CNetChan bandwidth for fast, stall-free Lua file downloads
    //    (anti-fragmentation MTU=1180 + paced splitrate avoids VPN/anti-DDoS retransmit stalls)
    if (g_cfg.enable_network_turbo) {
        SetConVarInt(icvar, fnFindVar, isCvar007, "rate",                       g_cfg.net_rate,                applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_maxfragments",           24576,                         applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_splitpacket_maxrate",    g_cfg.net_splitpacket_maxrate, applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_splitrate",              g_cfg.net_splitrate,           applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_maxroutable",            g_cfg.net_maxroutable,         applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_queued_packet_thread",   1,                             applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_compresspackets",        1,                             applied);
        SetConVarInt(icvar, fnFindVar, isCvar007, "net_compresspackets_minsize",1024,                          applied);
        // Only raise cl_cmdrate/cl_updaterate while idle in menu; never fight server-negotiated tickrate during connect/Lua DL!
        if (!g_inGameClientActive.load(std::memory_order_relaxed) &&
            !FastJoin_IsInProgress()) {
            SetConVarInt(icvar, fnFindVar, isCvar007, "cl_cmdrate",             66,      applied);
            SetConVarInt(icvar, fnFindVar, isCvar007, "cl_updaterate",          66,      applied);
        }
    }

    if (applied > 0) {
        TurboLog("CVar Enforcer [%s/%s/Preset=%s]: applied %d engine optimizations.",
                 phase, isCvar007 ? "VEngineCvar007" : "VEngineCvar004", TurboPresetName(g_cfg.preset), applied);
    }
}

static std::atomic<bool>     g_pendingApplyCVars{false};
static std::atomic<bool>     g_postBootCVarsApplied{false};
static std::atomic<uint64_t> g_postSpawnCvarTick{0};

void EnginePatch_RequestApplyCVars() {
    g_pendingApplyCVars.store(true, std::memory_order_release);
}

void EnginePatch_OnHotReloadMainThread() {
    TurboLoadConfig();
    ApplyEngineCVarsMainThread("HotReload-Shift+F11");
    TurboConsoleMsg("[GModTurbo v6.1] Hot-reloaded gmod_turbo.ini | Preset=%s | State=%s | Res=%s | Bone=%s | HiZ=%s | SP=%s | Part=%s | Interp=%s | VGUI=%s | FS=%s",
                    TurboPresetName(g_cfg.preset),
                    g_cfg.enable_state_cache ? "ON" : "OFF",
                    g_cfg.enable_resource_cache ? "ON" : "OFF",
                    g_cfg.enable_bone_cache ? "ON" : "OFF",
                    g_cfg.enable_hiz_occlusion ? "ON" : "OFF",
                    g_cfg.enable_staticprop_cull ? "ON" : "OFF",
                    g_cfg.enable_particle_cull ? "ON" : "OFF",
                    g_cfg.enable_interp_throttle ? "ON" : "OFF",
                    g_cfg.enable_surface_turbo ? "ON" : "OFF",
                    g_cfg.enable_filesystem_cache ? "ON" : "OFF");
}

static std::atomic<bool> g_combatProfActive{false};
static std::atomic<bool> g_luaHookProfRequest{false};

// Safe in-process readable address check for x64 stack unwinding while target thread is suspended
static bool IsReadableMemoryRange(uintptr_t addr, size_t len) {
    if (addr < 0x10000ULL || addr + len < addr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    DWORD p = mbi.Protect & 0xFF;
    if (p == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD)) return false;
    uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (addr + len) <= regionEnd;
}

static bool IsSystemWaitModuleName(const char* name) {
    return _stricmp(name, "ntdll.dll") == 0 ||
           _stricmp(name, "win32u.dll") == 0 ||
           _stricmp(name, "KERNELBASE.dll") == 0 ||
           _stricmp(name, "KERNEL32.dll") == 0 ||
           _stricmp(name, "ucrtbase.dll") == 0;
}

void EnginePatch_StartCombatProfiler() {
    if (g_combatProfActive.exchange(true, std::memory_order_acq_rel)) {
        TurboConsoleMsg("[GModTurbo v6.1] Combat Profiler already running (wait for 10s capture to finish)...");
        return;
    }

    // Trigger companion 10s Client Lua Hook Profiler on Main Thread!
    g_luaHookProfRequest.store(true, std::memory_order_release);

    DWORD mainTid   = g_mainThreadId;
    DWORD renderTid = g_renderThreadId.load(std::memory_order_relaxed);

    TurboConsoleMsg("[GModTurbo v6.1] Combat + Wait-Stack + Lua Hook Profiler STARTED (10s @ 100Hz on Main TID=%lu + Render TID=%lu)...",
                    mainTid, renderTid);

    std::thread([mainTid, renderTid]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

        struct ModRange { uintptr_t base; uintptr_t end; std::string name; bool isSys; };
        auto snapshotMods = []() {
            std::vector<ModRange> list;
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
            if (snap != INVALID_HANDLE_VALUE) {
                MODULEENTRY32 me{};
                me.dwSize = sizeof(me);
                if (Module32First(snap, &me)) {
                    do {
                        uintptr_t b = reinterpret_cast<uintptr_t>(me.modBaseAddr);
                        list.push_back(ModRange{ b, b + me.modBaseSize, me.szModule, IsSystemWaitModuleName(me.szModule) });
                    } while (Module32Next(snap, &me));
                }
                CloseHandle(snap);
            }
            return list;
        };

        std::vector<ModRange> mods = snapshotMods();
        auto findMod = [&](uintptr_t ip) -> const ModRange* {
            for (const auto& m : mods) {
                if (ip >= m.base && ip < m.end) return &m;
            }
            return nullptr;
        };

        // Unwind x64 callstack up to 10 frames to find the first non-OS caller behind ntdll!ZwWait* / ZwReadFile
        auto unwindFirstGameCaller = [&](CONTEXT ctx) -> uintptr_t {
            for (int depth = 0; depth < 10; ++depth) {
                if (ctx.Rip < 0x10000ULL || ctx.Rsp < 0x10000ULL) break;
                const ModRange* m = findMod(static_cast<uintptr_t>(ctx.Rip));
                if (m && !m->isSys) {
                    return static_cast<uintptr_t>(ctx.Rip);
                }
                DWORD64 imgBase = 0;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imgBase, nullptr);
                if (fn) {
                    PVOID handlerData = nullptr;
                    DWORD64 establisherFrame = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, imgBase, ctx.Rip, fn, &ctx,
                                     &handlerData, &establisherFrame, nullptr);
                } else {
                    // Leaf frame: return address is at [RSP]
                    if (!IsReadableMemoryRange(static_cast<uintptr_t>(ctx.Rsp), sizeof(uintptr_t))) break;
                    ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
                    ctx.Rsp += 8;
                }
            }
            return 0;
        };

        HANDLE hMain = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, mainTid);
        HANDLE hRend = (renderTid != 0 && renderTid != mainTid)
                       ? OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, renderTid)
                       : nullptr;

        std::vector<uintptr_t> mainRips;
        std::vector<uintptr_t> rendRips;
        std::vector<std::pair<uintptr_t, uintptr_t>> mainWaitCallers;
        mainRips.reserve(1050);
        rendRips.reserve(1050);
        mainWaitCallers.reserve(400);

        uint64_t f0 = g_stats.frames.load(std::memory_order_relaxed);
        uint64_t t0 = GetTickCount64();

        for (int i = 0; i < 1000 && g_running.load(std::memory_order_relaxed); ++i) {
            Sleep(10);
            if (hMain && SuspendThread(hMain) != (DWORD)-1) {
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                if (GetThreadContext(hMain, &ctx)) {
                    uintptr_t rip = static_cast<uintptr_t>(ctx.Rip);
                    mainRips.push_back(rip);
                    const ModRange* m = findMod(rip);
                    if (m && m->isSys) {
                        uintptr_t caller = unwindFirstGameCaller(ctx);
                        if (caller != 0) {
                            mainWaitCallers.emplace_back(rip, caller);
                        }
                    }
                }
                ResumeThread(hMain);
            }
            if (hRend && SuspendThread(hRend) != (DWORD)-1) {
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL;
                if (GetThreadContext(hRend, &ctx)) {
                    rendRips.push_back(static_cast<uintptr_t>(ctx.Rip));
                }
                ResumeThread(hRend);
            }
        }

        uint64_t f1 = g_stats.frames.load(std::memory_order_relaxed);
        uint64_t dtMs = GetTickCount64() - t0;
        double sec = dtMs > 0 ? double(dtMs) / 1000.0 : 1.0;
        double avgFps = double(f1 - f0) / sec;

        if (hMain) CloseHandle(hMain);
        if (hRend) CloseHandle(hRend);

        // Refresh module list once at end in case any DLL loaded mid-capture
        mods = snapshotMods();

        auto formatAddr = [&](uintptr_t ip, char* out, size_t cap) {
            const ModRange* hit = findMod(ip);
            if (hit) {
                uint32_t rva = static_cast<uint32_t>((ip - hit->base) & ~uintptr_t(0x1F));
                snprintf(out, cap, "%s+0x%X", hit->name.c_str(), rva);
            } else {
                snprintf(out, cap, "<JIT/Unknown>");
            }
        };

        auto reportThread = [&](const char* title, const std::vector<uintptr_t>& rips, int topN) {
            if (rips.empty()) return;
            std::unordered_map<std::string, uint32_t> byMod;
            std::unordered_map<std::string, uint32_t> byBucket;
            char kbuf[128];

            for (uintptr_t ip : rips) {
                const ModRange* hit = findMod(ip);
                if (hit) {
                    byMod[hit->name]++;
                    uint32_t rva = static_cast<uint32_t>((ip - hit->base) & ~uintptr_t(0x1F));
                    snprintf(kbuf, sizeof(kbuf), "%s+0x%X", hit->name.c_str(), rva);
                    byBucket[kbuf]++;
                } else {
                    byMod["<JIT/Unknown>"]++;
                    byBucket["<JIT/Unknown>"]++;
                }
            }

            std::vector<std::pair<std::string, uint32_t>> modVec(byMod.begin(), byMod.end());
            std::sort(modVec.begin(), modVec.end(), [](const auto& a, const auto& b) { return a.second > b.second; });

            std::string modLine;
            for (size_t i = 0; i < modVec.size() && i < 6; ++i) {
                char tmp[96];
                snprintf(tmp, sizeof(tmp), "%s%s(%.1f%%)", i ? ", " : "",
                         modVec[i].first.c_str(), 100.0 * double(modVec[i].second) / double(rips.size()));
                modLine += tmp;
            }
            TurboConsoleMsg("[CombatProf %s MODS | %zu samples] %s", title, rips.size(), modLine.c_str());

            std::vector<std::pair<std::string, uint32_t>> hotVec(byBucket.begin(), byBucket.end());
            std::sort(hotVec.begin(), hotVec.end(), [](const auto& a, const auto& b) { return a.second > b.second; });

            std::string hotLine;
            for (size_t i = 0; i < hotVec.size() && i < static_cast<size_t>(topN); ++i) {
                char tmp[96];
                snprintf(tmp, sizeof(tmp), "%s%s(%.1f%%)", i ? ", " : "",
                         hotVec[i].first.c_str(), 100.0 * double(hotVec[i].second) / double(rips.size()));
                hotLine += tmp;
            }
            TurboConsoleMsg("[CombatProf %s TOP-%d] %s", title, topN, hotLine.c_str());
        };

        TurboConsoleMsg("========== [GModTurbo v6.1 Combat Profiler DONE: %.1f FPS over %.1fs | Preset=%s | Draws/f=%.0f] ==========",
                        avgFps, sec, TurboPresetName(g_cfg.preset), g_stats.last_avg_draws.load(std::memory_order_relaxed));
        reportThread("MAIN", mainRips, 8);

        if (!mainWaitCallers.empty() && !mainRips.empty()) {
            std::unordered_map<std::string, uint32_t> byCaller;
            char wbuf[96], cbuf[96], pairBuf[200];
            for (const auto& pr : mainWaitCallers) {
                formatAddr(pr.first, wbuf, sizeof(wbuf));
                formatAddr(pr.second, cbuf, sizeof(cbuf));
                snprintf(pairBuf, sizeof(pairBuf), "%s<-%s", wbuf, cbuf);
                byCaller[pairBuf]++;
            }
            std::vector<std::pair<std::string, uint32_t>> wVec(byCaller.begin(), byCaller.end());
            std::sort(wVec.begin(), wVec.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            std::string wLine;
            for (size_t i = 0; i < wVec.size() && i < 6; ++i) {
                char tmp[224];
                snprintf(tmp, sizeof(tmp), "%s%s(%.1f%%)", i ? ", " : "",
                         wVec[i].first.c_str(), 100.0 * double(wVec[i].second) / double(mainRips.size()));
                wLine += tmp;
            }
            TurboConsoleMsg("[CombatProf MAIN WAIT-CALLERS | %zu/%zu] %s",
                            mainWaitCallers.size(), mainRips.size(), wLine.c_str());
        }

        if (!rendRips.empty()) {
            reportThread("RENDER", rendRips, 5);
        }
        g_combatProfActive.store(false, std::memory_order_release);
    }).detach();
}

void EnginePatch_PrintLiveStatus() {
    RefreshThreadPoolCount();
    uint64_t stTot  = g_stats.state_calls_total.load(std::memory_order_relaxed);
    uint64_t stFilt = g_stats.state_calls_filtered.load(std::memory_order_relaxed);
    uint64_t cTot   = g_stats.const_calls_total.load(std::memory_order_relaxed);
    uint64_t cFilt  = g_stats.const_calls_filtered.load(std::memory_order_relaxed);
    uint64_t rTot   = g_stats.res_calls_total.load(std::memory_order_relaxed);
    uint64_t rFilt  = g_stats.res_calls_filtered.load(std::memory_order_relaxed);
    double stPct = stTot > 0 ? (100.0 * (double)stFilt / (double)stTot) : 0.0;
    double cPct  = cTot  > 0 ? (100.0 * (double)cFilt  / (double)cTot)  : 0.0;
    double rPct  = rTot  > 0 ? (100.0 * (double)rFilt  / (double)rTot)  : 0.0;

    TurboConsoleMsg(
        "[GModTurbo v6.1] Preset=%s | Backend=%s | FPS=%.1f (1%% Low: %.1f) | DrawCalls/f=%.0f\n"
        "  CPU: %uP/%uE | Pool=%u | FastBoot=%lluMB(%.0fms) | State=%.1f%% Const=%.1f%% Res=%.1f%%\n"
        "  DeepTurbo: Bones=%llu | HiZ=%llu (%llu tris) | SP=%llu | Small=%llu | Part=%llu | Interp=%llu | FS=%llu | VGUI=%llu/%llu/%llu | Shadows=%llu | Slab=%llu\n"
        "  LuaJIT: %llu states (%dMB, %llu GC) | Workshop: %llu q / %llu ext | LuaCache: %llu async",
        TurboPresetName(g_cfg.preset),
        g_stats.dxvk_active.load() ? "DXVK 3.2 Vulkan" : "Native DX9",
        g_stats.last_avg_fps.load(std::memory_order_relaxed),
        g_stats.last_low1_fps.load(std::memory_order_relaxed),
        g_stats.last_avg_draws.load(std::memory_order_relaxed),
        g_topo.pCorePhysicalCount, g_topo.eCoreCount,
        g_stats.threadpool_threads.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.prewarmed_mb.load(std::memory_order_relaxed),
        g_stats.prewarm_ms.load(std::memory_order_relaxed),
        stPct, cPct, rPct,
        (unsigned long long)g_stats.bones_cached_hits.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.hiz_culled_models.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.hiz_occluder_tris.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.staticprops_culled.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.small_models_culled.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.particles_culled.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.interp_throttled.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.fs_neg_cache_hits.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.surface_text_hits.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.surface_rgba_skipped.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.surface_draw_skipped.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.shadows_throttled.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.slab_alloc_hits.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.luajit_states_patched.load(std::memory_order_relaxed),
        g_cfg.luajit_maxmcode_kb / 1024,
        (unsigned long long)g_stats.luajit_gc_steps.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.workshop_queued.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.workshop_extracted.load(std::memory_order_relaxed),
        (unsigned long long)g_stats.lua_files_cached_async.load(std::memory_order_relaxed));
}

// ---------------------------------------------------------------------------
// 3. lua_shared.dll LuaJIT 2.1.0-beta3 Native VM + Frame-Budgeted GC Hook
// ---------------------------------------------------------------------------
using FnCreateLuaInterface = void*     (*)(void* pLuaShared, unsigned char stateType, bool renew);
using FnCloseLuaInterface  = void      (*)(void* pLuaShared, void* pLuaIface);
using FnGetLuaInterface    = void*     (*)(void* pLuaShared, unsigned char stateType);
using FnLuaInterfaceInit            = uintptr_t (*)(void* pLuaIface, void* pCallback, bool bLoadStandardLibraries);
using FnLuaInterfaceCycle           = void      (*)(void* pLuaIface);
using FnLuaInterfaceFindAndRunScript = bool     (*)(void* pLuaIface, const char* filename, bool bRun, bool bShowErrors, const char* strType, bool bNoReturns);

using FnLuaGetTop     = int         (*)(void* L);
using FnLuaSetTop     = void        (*)(void* L, int idx);
using FnLuaLoadString = int         (*)(void* L, const char* s);
using FnLuaPCall      = int         (*)(void* L, int nargs, int nresults, int errfunc);
using FnLuaToLString  = const char* (*)(void* L, int idx, size_t* len);
using FnLuaGC         = int         (*)(void* L, int what, int data);
using FnLuaJITSetMode = int         (*)(void* L, int idx, int mode);

static constexpr int kLUA_GCCOUNT = 3;
static constexpr int kLUA_GCSTEP       = 5;
static constexpr int kLUA_GCSETPAUSE   = 6;
static constexpr int kLUA_GCSETSTEPMUL = 7;
static constexpr int kLUAJIT_MODE_ENGINE = 0x0000;
static constexpr int kLUAJIT_MODE_ON     = 0x0100;

static FnCreateLuaInterface g_origCreateLuaInterface = nullptr;
static FnCloseLuaInterface  g_origCloseLuaInterface  = nullptr;
static FnLuaInterfaceInit             g_origLuaInterfaceInit             = nullptr;
static FnLuaInterfaceCycle            g_origLuaInterfaceCycle            = nullptr;
static FnLuaInterfaceFindAndRunScript g_origLuaInterfaceFindAndRunScript = nullptr;
static FnLuaGetTop          g_lua_gettop             = nullptr;
static FnLuaSetTop          g_lua_settop             = nullptr;
static FnLuaLoadString      g_luaL_loadstring        = nullptr;
static FnLuaPCall           g_lua_pcall              = nullptr;
static FnLuaToLString       g_lua_tolstring          = nullptr;
static FnLuaGC              g_lua_gc                 = nullptr;
static FnLuaJITSetMode      g_luaJIT_setmode         = nullptr;

static std::atomic<bool>  g_luaSharedHooked{false};
static std::atomic<bool>  g_luaVTableHooked{false};
static std::atomic<void*> g_clientLuaIface{nullptr};
static std::mutex         g_luaHookMutex;

static LARGE_INTEGER g_lastCycleQpc{};
static bool          g_prevF11Down     = false;
static uint64_t      g_lastHotkeyTick  = 0;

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
            "      'maxtrace=%d','maxrecord=24000','maxirconst=2500',"
            "      'maxside=600','maxsnap=2000','sizemcode=128',"
            "      'maxmcode=%d','hotloop=32','hotexit=8',"
            "      'loopunroll=30','instunroll=10','callunroll=10',"
            "      'recunroll=4','tryside=24'"
            "    ) "
            "  end "
            "end",
            g_cfg.luajit_maxtrace, g_cfg.luajit_maxmcode_kb);

        if (g_luaL_loadstring(L, script) == 0) {
            if (g_lua_pcall(L, 0, 0, 0) == 0) {
                uint64_t n = g_stats.luajit_states_patched.fetch_add(1, std::memory_order_relaxed) + 1;
                TurboLog("LuaJIT Turbo: Tuned lua_State=%p (#%llu: maxmcode=%dKB, maxtrace=%d, GC pause=%d stepmul=%d, budgetGC=%d)",
                         L, (unsigned long long)n, g_cfg.luajit_maxmcode_kb, g_cfg.luajit_maxtrace,
                         g_cfg.luajit_gc_pause, g_cfg.luajit_gc_stepmul, g_cfg.enable_frame_budget_gc ? 1 : 0);
            } else {
                const char* err = g_lua_tolstring ? g_lua_tolstring(L, -1, nullptr) : "unknown";
                TurboLog("LuaJIT Turbo: pcall failed on %p: %s", L, err ? err : "null");
            }
        }
        g_lua_settop(L, savedTop);
    }
}

static constexpr int kLUA_GCSTOP    = 0;
static constexpr int kLUA_GCRESTART = 1;
static constexpr int kLUAJIT_MODE_OFF    = 0x0000;

static std::atomic<bool>     g_fastJoinInProgress{false};
static std::atomic<bool>     g_fastJoinGcDeferred{false};
static std::atomic<bool>     g_fastJoinJitDeferred{false};
static std::atomic<bool> g_joinHotLoops{false};
static std::atomic<uint64_t> g_joinScriptUs{0},g_joinLongestUs{0};
static std::atomic<unsigned> g_joinScriptCalls{0},g_joinMatBeforeLua{0};
static std::atomic<bool>     g_fastJoinSrvGcDeferred{false};
static std::atomic<bool>     g_fastJoinSrvJitDeferred{false};
static std::atomic<uint64_t> g_fastJoinSrvStartTick{0};
static std::atomic<uint32_t> g_fastJoinSrvCycles{0};
static std::atomic<bool>     g_fastBootMenuGcDeferred{false};
static std::atomic<bool>     g_fastBootMenuJitDeferred{false};
static std::atomic<uint64_t> g_fastBootMenuStartTick{0};
static std::atomic<uint32_t> g_fastBootMenuCycles{0};
static std::atomic<void*>    g_serverLuaIface{nullptr};
static std::atomic<void*>    g_menuLuaIface{nullptr};
static std::atomic<uint64_t> g_fastJoinGcStartTick{0};
static std::atomic<uint32_t> g_fastJoinClientCycles{0};
static std::atomic<uint64_t> g_fastJoinConnectTick{0};
static std::atomic<uint64_t> g_fastJoinWorkshopDoneTick{0};
static std::atomic<uint64_t> g_fastJoinLuaInitTick{0};
static std::atomic<uint64_t> g_fastJoinSpawnedTick{0};
static std::atomic<int64_t> g_worldStartQpc{0},g_spkFrameStartQpc{0};
static std::atomic<uint64_t> g_spkFrameSeq{0};
static std::atomic<uint64_t> g_fastJoinLastPrewarmTick{0};
static std::atomic<uint32_t> g_fastJoinSessionMatSkips{0};
static std::atomic<uint64_t> g_fastJoinSessionBurstBase{0};

// ---------------------------------------------------------------------------
// VMaterialSystem080 Hooks:
//   - vt[70] UncacheUnusedMaterials(bool bRecomputeStateSnapshots):
//     FastDisconnect v4.3 forces bRecomputeStateSnapshots=false when leaving a
//     server to Main Menu (still frees unused textures safely, skips multi-second
//     full CTransitionTable snapshot recomputation!).
//   - vt[71] CacheUsedMaterials(): telemetry & FastJoin coordination.
// ---------------------------------------------------------------------------
using FnUncacheUnusedMaterials = void (*)(void* self, bool bRecomputeStateSnapshots);
using FnCacheUsedMaterials     = void (*)(void* self);
static FnUncacheUnusedMaterials g_origUncacheUnusedMaterials = nullptr;
static FnCacheUsedMaterials     g_origCacheUsedMaterials     = nullptr;
static std::atomic<bool>        g_matSysHooked{false};
static std::mutex               g_matSysHookMtx;
static std::atomic<uint64_t>    g_lastDisconnectTickMs{0};
static std::atomic<bool>        g_cefDemotedActive{false};

static void RestoreChromiumPriorityNow() {
    if (!g_cefDemotedActive.exchange(false, std::memory_order_acq_rel)) return;
    DWORD myPid = GetCurrentProcessId();
    DWORD_PTR fullMask = g_topo.allMask;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (pe.th32ParentProcessID == myPid && pe.th32ProcessID != myPid) {
                    HANDLE hChild = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                    if (hChild) {
                        SetPriorityClass(hChild, NORMAL_PRIORITY_CLASS);
                        if (fullMask != 0) SetProcessAffinityMask(hChild, fullMask);
                        CloseHandle(hChild);
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    static FnNtQueryInfoThread fnNtQueryThread = reinterpret_cast<FnNtQueryInfoThread>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    if (!fnNtQueryThread) return;

    HANDLE tsnap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (tsnap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        if (Thread32First(tsnap, &te)) {
            do {
                if (te.th32OwnerProcessID != myPid) continue;
                HANDLE hTh = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, FALSE, te.th32ThreadID);
                if (!hTh) continue;
                uintptr_t startAddr = 0;
                if (fnNtQueryThread(hTh, kThreadQuerySetWin32StartAddress, &startAddr, sizeof(startAddr), nullptr) == 0 && startAddr != 0) {
                    if (AddressInModule(startAddr, "libcef.dll") ||
                        AddressInModule(startAddr, "html_chromium.dll") ||
                        AddressInModule(startAddr, "chrome_elf.dll") ||
                        AddressInModule(startAddr, "bass.dll")) {
                        if (fullMask != 0) SetThreadAffinityMask(hTh, fullMask);
                        SetThreadPriority(hTh, THREAD_PRIORITY_NORMAL);
                    }
                }
                CloseHandle(hTh);
            } while (Thread32Next(tsnap, &te));
        }
        CloseHandle(tsnap);
    }
}

static void Hook_UncacheUnusedMaterials(void* self, bool bRecomputeStateSnapshots) {
    if (!g_origUncacheUnusedMaterials) return;
    bool inDisconnect = false;
    if (g_cfg.enable_fast_disconnect) {
        uint64_t now = GetTickCount64();
        uint64_t lastDisc = g_lastDisconnectTickMs.load(std::memory_order_relaxed);
        if ((lastDisc != 0 && (now - lastDisc) < 15000ULL) ||
            (!g_inGameClientActive.load(std::memory_order_relaxed) && g_fastJoinConnectTick.load(std::memory_order_relaxed) != 0)) {
            inDisconnect = true;
        }
    }

    bool useRecompute = inDisconnect ? false : bRecomputeStateSnapshots;
    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    g_origUncacheUnusedMaterials(self, useRecompute);
    QueryPerformanceCounter(&t1);
    double ms = (freq.QuadPart > 0) ? double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart) : 0.0;
    if (inDisconnect || ms >= 80.0) {
        TurboLog("FastDisconnect: UncacheUnusedMaterials(recompute %d->%d) completed in %.0f ms.",
                 bRecomputeStateSnapshots ? 1 : 0, useRecompute ? 1 : 0, ms);
        TurboLogFlush();
    }
}

bool EnginePatch_ClientActive() {
    return g_inGameClientActive.load(std::memory_order_acquire) || g_hud.in_world.load(std::memory_order_acquire);
}

bool FastJoin_IsInProgress() {
    if (!g_fastJoinInProgress.load(std::memory_order_acquire)) return false;
    uint64_t now = GetTickCount64();
    uint64_t t0 = g_fastJoinConnectTick.load(std::memory_order_relaxed);
    uint64_t tAct = g_hud.last_active_tick.load(std::memory_order_relaxed);
    uint64_t latest = std::max(t0, tAct);
    // Keep session alive while downloads are active; expire only after 90s of total inactivity
    if (latest > 0 && (now - latest) > 90000ULL) {
        g_fastJoinInProgress.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

static void Hook_CacheUsedMaterials(void* self) {
    if (!g_origCacheUsedMaterials) return;
    if (FastJoin_IsInProgress()) {
        // NEVER skip CacheUsedMaterials(): CMaterial::Precache() sets m_VertexFormat; skipping it
        // leaves VertexFormat=0 and crashes CMeshDX8::LockVertexBuffer on the next quad!
        LARGE_INTEGER freq{}, t0{}, t1{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        matfiles::Window files(g_cfg.enable_filesystem_cache && g_fastJoinWorkshopDoneTick.load() &&
                               !g_hud.dl_pending.load() && !g_hud.dl_active.load());
        g_origCacheUsedMaterials(self);
        QueryPerformanceCounter(&t1);
        double ms = (freq.QuadPart > 0) ? double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart) : 0.0;
        g_fastJoinSessionMatSkips.fetch_add(static_cast<uint32_t>(ms + 0.5), std::memory_order_relaxed);
        if (!g_fastJoinLuaInitTick.load()) g_joinMatBeforeLua.fetch_add(uint32_t(ms+.5));
        TurboLog("FastJoin [%s]: CacheUsedMaterials %.0f ms | metadata=%u reused=%u",
                 FastJoinModeName(g_cfg.fastjoin_mode),ms,files.probes,files.hits);
        return;
    }
    g_origCacheUsedMaterials(self);
}

// ---------------------------------------------------------------------------
// shaderapidx9.dll CTransitionTable::CreateTransitionOps O(N^2) Dedup Bypass
// Eliminates 1.6-2.5s of redundant byte-by-byte memcmp substring scanning
// across 50,000+ state transitions during map load (16.7MB buffer headroom).
// ---------------------------------------------------------------------------
static std::atomic<bool> g_shaderApiPatched{false};

static void TryPatchShaderApiTransitionDedup() {
    if (g_shaderApiPatched.load(std::memory_order_acquire)) return;
    HMODULE hSh = GetModuleHandleA("shaderapidx9.dll");
    if (!hSh) return;

    // Verified unique signatures in shaderapidx9.dll CTransitionTable::CreateTransitionOps:
    //   x86-64 beta:  48 63 8E A0 02 00 00  85 C9  0F 8E ?? ?? 00 00  48 8B AE C0 02 00 00  4C 8B E1
    //   public win64: 8B AE A0 02 00 00     85 ED  0F 8E ?? ?? 00 00  4C 8B BE C0 02 00 00
    static const int16_t kDedupPatBeta[] = {
        0x48, 0x63, 0x8E, 0xA0, 0x02, 0x00, 0x00,
        0x85, 0xC9,
        0x0F, 0x8E, -1, -1, 0x00, 0x00,
        0x48, 0x8B, 0xAE, 0xC0, 0x02, 0x00, 0x00,
        0x4C, 0x8B, 0xE1
    };
    static const int16_t kDedupPatPub[] = {
        0x8B, 0xAE, 0xA0, 0x02, 0x00, 0x00,
        0x85, 0xED,
        0x0F, 0x8E, -1, -1, 0x00, 0x00,
        0x4C, 0x8B, 0xBE, 0xC0, 0x02, 0x00, 0x00
    };
    size_t jleOffset = 9;
    uint8_t* hit = FindPatternInModule(hSh, kDedupPatBeta, sizeof(kDedupPatBeta) / sizeof(kDedupPatBeta[0]));
    if (!hit) {
        hit = FindPatternInModule(hSh, kDedupPatPub, sizeof(kDedupPatPub) / sizeof(kDedupPatPub[0]));
        jleOffset = 8;
    }
    if (!hit) {
        g_shaderApiPatched.store(true, std::memory_order_release);
        return;
    }

    uint8_t* jleInstr = hit + jleOffset;
    int32_t origRel = *reinterpret_cast<int32_t*>(jleInstr + 2);
    // Replace 6-byte `0F 8E rel32` (jle target) with 5-byte `E9 (rel32+1)` + `90` (jmp target; nop)
    int32_t jmpRel = origRel + 1;
    DWORD oldProt = 0;
    if (VirtualProtect(jleInstr, 6, PAGE_EXECUTE_READWRITE, &oldProt)) {
        jleInstr[0] = 0xE9;
        std::memcpy(jleInstr + 1, &jmpRel, 4);
        jleInstr[5] = 0x90;
        VirtualProtect(jleInstr, 6, oldProt, &oldProt);
        FlushInstructionCache(GetCurrentProcess(), jleInstr, 6);
        g_shaderApiPatched.store(true, std::memory_order_release);
        TurboLog("FastJoin: Patched shaderapidx9.dll CTransitionTable O(N^2) substring dedup at %p (instant MatCache!).", jleInstr);
    }
}

static void TryHookMaterialSystem() {
    if (g_matSysHooked.load(std::memory_order_acquire)) return;
    HMODULE hMat = GetModuleHandleA("materialsystem.dll");
    if (!hMat) return;

    std::lock_guard<std::mutex> lk(g_matSysHookMtx);
    if (g_matSysHooked.load(std::memory_order_relaxed)) return;

    auto fnCreateIface = reinterpret_cast<FnCreateInterface>(GetProcAddress(hMat, "CreateInterface"));
    if (!fnCreateIface) return;

    void* pMat = fnCreateIface("VMaterialSystem080", nullptr);
    if (!pMat) return;

    void** vt = *reinterpret_cast<void***>(pMat);
    if (!vt || !vt[66] || !vt[67] || !vt[70] || !vt[71]) return;

    // Auto-detect VMaterialSystem080 vtable layout:
    //   public win64: UncacheUnusedMaterials(bool) = vt[66] (has `movzx ebp, dl` = 0F B6 EA), CacheUsedMaterials() = vt[67]
    //                 (vt[70] is CreateMaterial taking char* in rdx: `mov rax, rdx` = 48 8B C2 -> hooking vt[70] crashes!)
    //   x86-64 beta:  UncacheUnusedMaterials(bool) = vt[70], CacheUsedMaterials() = vt[71]
    auto hasSeq = [](void* fn, const uint8_t* seq, size_t len, size_t maxBytes) -> bool {
        const auto* p = reinterpret_cast<const uint8_t*>(fn);
        for (size_t i = 0; i + len <= maxBytes; ++i) {
            if (std::memcmp(p + i, seq, len) == 0) return true;
        }
        return false;
    };
    static const uint8_t kMovzxEbpDl[] = { 0x0F, 0xB6, 0xEA };
    static const uint8_t kMovRaxRdx[]  = { 0x48, 0x8B, 0xC2 };
    bool isPublicLayout = hasSeq(vt[66], kMovzxEbpDl, sizeof(kMovzxEbpDl), 48) ||
                          hasSeq(vt[70], kMovRaxRdx, sizeof(kMovRaxRdx), 24);
    int slotUncache = isPublicLayout ? 66 : 70;
    int slotCache   = isPublicLayout ? 67 : 71;

    DWORD oldProt = 0;
    if (VirtualProtect(&vt[slotUncache], sizeof(void*) * 2, PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origUncacheUnusedMaterials = reinterpret_cast<FnUncacheUnusedMaterials>(vt[slotUncache]);
        g_origCacheUsedMaterials     = reinterpret_cast<FnCacheUsedMaterials>(vt[slotCache]);
        vt[slotUncache] = reinterpret_cast<void*>(Hook_UncacheUnusedMaterials);
        vt[slotCache]   = reinterpret_cast<void*>(Hook_CacheUsedMaterials);
        VirtualProtect(&vt[slotUncache], sizeof(void*) * 2, oldProt, &oldProt);
        g_matSysHooked.store(true, std::memory_order_release);
        TurboLog("FastJoin + FastDisconnect: Hooked VMaterialSystem080::UncacheUnusedMaterials (vt[%d]) & CacheUsedMaterials (vt[%d]).",
                 slotUncache, slotCache);
    }
}

void FastJoin_TouchLuaActivity() {
    uint64_t now = GetTickCount64();
    g_hud.lua_last_tick.store(now, std::memory_order_relaxed);
    g_hud.last_active_tick.store(now, std::memory_order_relaxed);
}

void FastJoin_OnConnectStart(const char* address) {
    g_startupScanOver.store(true, std::memory_order_release);
    if (!g_cfg.enable_fast_join) return;
    if (FastJoin_IsInProgress()) {
        g_hud.last_active_tick.store(GetTickCount64(), std::memory_order_relaxed);
        return;
    }

    uint64_t now = GetTickCount64();
    uint64_t prev = g_fastJoinLastPrewarmTick.load(std::memory_order_relaxed);
    // Debounce: don't re-arm connect session more than once every 12s
    if (prev && now - prev < 12000ULL) return;
    if (!g_fastJoinLastPrewarmTick.compare_exchange_strong(prev, now)) return;

    g_fastJoinConnectTick.store(now, std::memory_order_release);
    g_fastJoinWorkshopDoneTick.store(0, std::memory_order_relaxed);
    g_fastJoinLuaInitTick.store(0, std::memory_order_relaxed);
    g_worldStartQpc.store(0);
    g_fastJoinSpawnedTick.store(0, std::memory_order_relaxed);
    g_fastJoinSessionMatSkips.store(0, std::memory_order_relaxed);
    g_joinMatBeforeLua=0;
    g_joinScriptUs=0;
    g_joinLongestUs=0;
    g_joinScriptCalls=0;
    g_stats.lua_spec_unpacked.store(0, std::memory_order_relaxed);
    g_fastJoinSessionBurstBase.store(g_stats.fastjoin_workshop_bursts.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_fastJoinInProgress.store(true, std::memory_order_release);
    g_hud.in_world.store(false, std::memory_order_release);
    g_hud.connect_start_tick.store(now, std::memory_order_relaxed);
    g_hud.lua_done.store(0, std::memory_order_relaxed);
    g_hud.lua_total.store(0, std::memory_order_relaxed);
    g_hud.lua_last_tick.store(0, std::memory_order_relaxed);
    g_hud.lua_cache_written.store(0, std::memory_order_relaxed);
    g_hud.lua_spec_ready.store(0, std::memory_order_relaxed);
    FileSystemTurbo_Invalidate();
    // Ensure latest cl_downloadfilter / fps_max_menu CVars are active before connect!
    EnginePatch_RequestApplyCVars();

    const bool remember=g_cfg.remember_join_files;
    const uint64_t server=remember && address ? joinplan::key(address) : 0;
    joinplan::recorder.begin(server,remember);
    WorkshopTurbo_StartLocalPrewarm(server,remember);
    // Read recent Lua pages concurrently with the initial connection handshake.
    const auto epoch=g_luaAhead.reset();
    const bool decode=g_cfg.enable_parallel_lua_unpack;
    try {
        std::thread([epoch,decode,server,remember] {
            try {
                auto active=[&] {
                    return g_luaAhead.gen.load()==epoch && FastJoin_IsInProgress() &&
                           !g_fastJoinLuaInitTick.load(std::memory_order_acquire);
                };
                const auto root=joinplan::gameRoot(g_moduleDir);
                auto plan=remember ? joinplan::select(joinplan::read(joinplan::historyPath(root)),server)
                                   : joinplan::Plan{};
                auto r=joinplan::prepareLua(root,plan,g_luaAhead,epoch,decode,EnginePatch_GetBgMask(),active);
                if (g_luaAhead.gen.load()!=epoch || !r.threads) return;
                g_stats.fastjoin_lua_prewarmed.store(r.files,std::memory_order_relaxed);
                TurboLog("FastJoin | cache/lua files=%u decoded=%u time=%.1f ms workers=%u planned=%zu",
                         r.files,r.decoded,r.ms,r.threads,r.planned);
            } catch (...) {}
        }).detach();
    } catch (...) {}
}

void FastJoin_OnWorkshopDone() {
    FileSystemTurbo_Invalidate();
    if (!g_fastJoinInProgress.load(std::memory_order_relaxed)) return;
    uint64_t expected = 0;
    if (g_fastJoinWorkshopDoneTick.compare_exchange_strong(expected, GetTickCount64(), std::memory_order_relaxed))
        WorkshopTurbo_StartPreLoadPrewarm();
}

static void FinishJoin(bool firstFrame) {
    // Guard against firing on the previous map's last frame during map-to-map reconnect!
    if (g_fastJoinLuaInitTick.load(std::memory_order_acquire) == 0) return;
    if (!g_fastJoinInProgress.exchange(false, std::memory_order_acq_rel)) return;
    FileSystemTurbo_Invalidate();
    // v5.0 Fix: Immediately mark in-world & clear loading HUD counters so HUD NEVER sticks after spawn!
    g_hud.in_world.store(true, std::memory_order_release);
    g_hud.queue_remaining.store(0, std::memory_order_relaxed);
    g_hud.dl_active.store(0, std::memory_order_relaxed);
    g_hud.dl_pending.store(0, std::memory_order_relaxed);
    g_hud.lua_last_tick.store(0, std::memory_order_relaxed);
    g_hud.last_active_tick.store(0, std::memory_order_relaxed);
    uint64_t now = GetTickCount64();
    if (firstFrame) {
        LARGE_INTEGER boundary{};
        QueryPerformanceCounter(&boundary);
        g_spkFrameStartQpc.store(boundary.QuadPart);
        g_spkFrameSeq.fetch_add(1,std::memory_order_release);
        g_worldStartQpc.store(boundary.QuadPart,std::memory_order_release);
    }
    g_fastJoinSpawnedTick.store(now, std::memory_order_release);
    // Re-enforce active preset CVars immediately after spawn AND again +2.5s later
    // (overrides server InitPostEntity scripts that silently disable r_3dsky / detail props / water!)
    EnginePatch_RequestApplyCVars();
    g_postSpawnCvarTick.store(now + 2500ULL, std::memory_order_release);

    uint64_t tConn = g_fastJoinConnectTick.load(std::memory_order_relaxed);
    uint64_t tWs   = g_fastJoinWorkshopDoneTick.load(std::memory_order_relaxed);
    uint64_t tLua  = g_fastJoinLuaInitTick.load(std::memory_order_relaxed);
    uint32_t matSk = g_fastJoinSessionMatSkips.load(std::memory_order_relaxed);
    uint64_t bursts = g_stats.fastjoin_workshop_bursts.load(std::memory_order_relaxed)
                    - g_fastJoinSessionBurstBase.load(std::memory_order_relaxed);

    if (firstFrame && tConn > 0 && now >= tConn) {
        TurboLog("FastJoin | script calls=%u outerMs=%.2f longestMs=%.2f matPreLuaMs=%u matWorldMs=%u (inclusive timings)",
                 g_joinScriptCalls.load(),g_joinScriptUs.load()/1000.,g_joinLongestUs.load()/1000.,
                 g_joinMatBeforeLua.load(),matSk-std::min(matSk,g_joinMatBeforeLua.load()));
        double totalSec    = double(now - tConn) / 1000.0;
        double wsSec       = (tWs >= tConn) ? double(tWs - tConn) / 1000.0 : 0.0;
        double preLuaSec   = (tLua >= tConn) ? double(tLua - tConn) / 1000.0 : 0.0;
        double luaWorldSec = (tLua >= tConn && now >= tLua) ? double(now - tLua) / 1000.0 : 0.0;
        g_stats.fastjoin_last_sec.store(totalSec, std::memory_order_relaxed);
        TurboConsoleMsg(
            "[GModTurbo v6.1] FastJoin [%s]: %.1fs to 1st 3D frame | Workshop ready: %.1fs (burst=%llu) | PreLua: %.1fs | StartingLua+World: %.1fs | MatCache: %ums | SpecLua: %llu",
            FastJoinModeName(g_cfg.fastjoin_mode), totalSec, wsSec, (unsigned long long)bursts,
            preLuaSec, luaWorldSec, matSk,
            (unsigned long long)g_stats.lua_spec_unpacked.load(std::memory_order_relaxed));
    }
    WorkshopTurbo_StopPrewarm();
    if (firstFrame) joinplan::recorder.finish();
    else {
        joinplan::recorder.begin(0,false);
        TurboLog("FastJoin | Lua startup timeout, no world frame recorded");
    }
}

void FastJoin_OnFirstWorldFrame() { FinishJoin(true); }

// ---------------------------------------------------------------------------
// SQLite WAL Turbo (v4.4: cl.db / mn.db / sv.db)
//   Stock GMod uses journal_mode=DELETE, creating & deleting cl.db-journal on
//   EVERY unbatched DarkRP sql.Query() (inventory, settings, jobs, cosmetics) ->
//   NTFS + Windows Defender sync microstutters! WAL + 64MB mmap kills them!
// ---------------------------------------------------------------------------
static std::atomic<void*> g_sqliteWalClientL{nullptr};
static std::atomic<void*> g_sqliteWalMenuL{nullptr};
static std::atomic<void*> g_sqliteWalServerL{nullptr};

static void TryApplySqliteWalTurbo(void* L, std::atomic<void*>& tracker, const char* stateName) {
    if (!L || !g_cfg.enable_sqlite_wal) return;
    if (tracker.load(std::memory_order_relaxed) == L) return;
    if (!g_lua_gettop || !g_lua_settop || !g_luaL_loadstring || !g_lua_pcall) return;

    int savedTop = g_lua_gettop(L);
    static const char* kSqliteWalScript =
        "if not (sql and sql.Query) then return '0' end "
        "local p = { "
        "  'PRAGMA journal_mode=WAL;', "
        "  'PRAGMA synchronous=OFF;', "
        "  'PRAGMA temp_store=MEMORY;', "
        "  'PRAGMA cache_size=-16384;', "
        "  'PRAGMA mmap_size=67108864;', "
        "  'PRAGMA busy_timeout=5000;' "
        "} "
        "for i = 1, #p do pcall(sql.Query, p[i]) end "
        "return '1'";
    if (g_luaL_loadstring(L, kSqliteWalScript) == 0 && g_lua_pcall(L, 0, 1, 0) == 0) {
        const char* ok = g_lua_tolstring ? g_lua_tolstring(L, -1, nullptr) : nullptr;
        if (ok && ok[0] == '1') {
            tracker.store(L, std::memory_order_release);
            TurboLog("SQLite Turbo v6.0: Enabled WAL + 64MB mmap + 16MB cache on %s (%p).", stateName, L);
        }
    }
    g_lua_settop(L, savedTop);
}

// Keep one-shot addon code interpreted but allow sustained startup loops to
// compile before the first playable frame. Fall back on older Lua runtimes.
static bool JoinLoopThreshold(void* L,bool loading) {
    if (!g_lua_gettop || !g_lua_settop || !g_luaL_loadstring || !g_lua_pcall) return false;
    const int top=g_lua_gettop(L);
    const char* script=loading ? "jit.opt.start('hotloop=256')" : "jit.opt.start('hotloop=32')";
    const bool ok=g_luaL_loadstring(L,script)==0 && g_lua_pcall(L,0,0,0)==0;
    g_lua_settop(L,top);
    return ok;
}

static uintptr_t Hook_LuaInterface_Init(void* pLuaIface, void* pCallback, bool bLoadStdLibs) {
    uintptr_t ret = g_origLuaInterfaceInit(pLuaIface, pCallback, bLoadStdLibs);
    if (pLuaIface) {
        void* L = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pLuaIface) + 8);
        if (L) {
            TuneLuaJITStateMainThread(L);

            // FastJoin Zero-Pause Starting Lua: pause GC (+ disable JIT compiler in Hyper/Absurd mode!)
            // Works on BOTH CLIENT (type=0) AND local singleplayer/listen SERVER (type=1)!
            if (g_cfg.enable_fast_join && pLuaIface == g_clientLuaIface.load(std::memory_order_relaxed)) {
                uint64_t now = GetTickCount64();
                if (g_fastJoinConnectTick.load(std::memory_order_relaxed) == 0) {
                    g_fastJoinConnectTick.store(now, std::memory_order_release);
                    g_fastJoinInProgress.store(true, std::memory_order_release);
                }
                g_fastJoinLuaInitTick.store(now, std::memory_order_release);

                if (g_lua_gc) {
                    g_lua_gc(L, kLUA_GCSTOP, 0);
                    g_fastJoinGcDeferred.store(true, std::memory_order_release);
                }
                bool jitOff = false;
                const bool hot=g_cfg.fastjoin_mode==1 && g_cfg.enable_luajit_turbo &&
                               g_luaJIT_setmode && JoinLoopThreshold(L,true);
                g_joinHotLoops.store(hot);
                g_fastJoinJitDeferred.store(hot);
                if (!hot && g_cfg.fastjoin_mode >= 1 && g_luaJIT_setmode) {
                    g_luaJIT_setmode(L, 0, kLUAJIT_MODE_ENGINE | kLUAJIT_MODE_OFF);
                    g_fastJoinJitDeferred.store(true, std::memory_order_release);
                    jitOff = true;
                }
                g_fastJoinGcStartTick.store(now, std::memory_order_relaxed);
                g_fastJoinClientCycles.store(0, std::memory_order_relaxed);
                TurboLog("FastJoin [%s]: Starting Lua burst active on CLIENT %p (GC=OFF, JIT=%s).",
                         FastJoinModeName(g_cfg.fastjoin_mode), L, hot ? "long loops" : jitOff ? "OFF->Interpreter" : "ON");
                TryApplySqliteWalTurbo(L, g_sqliteWalClientL, "CLIENT cl.db");
            } else if (g_cfg.enable_fast_join && g_cfg.fastjoin_mode >= 1 &&
                       pLuaIface == g_serverLuaIface.load(std::memory_order_relaxed)) {
                // Local singleplayer / listen server burst: accelerate server addon init!
                uint64_t now = GetTickCount64();
                if (g_lua_gc) {
                    g_lua_gc(L, kLUA_GCSTOP, 0);
                    g_fastJoinSrvGcDeferred.store(true, std::memory_order_release);
                }
                if (g_luaJIT_setmode) {
                    g_luaJIT_setmode(L, 0, kLUAJIT_MODE_ENGINE | kLUAJIT_MODE_OFF);
                    g_fastJoinSrvJitDeferred.store(true, std::memory_order_release);
                }
                g_fastJoinSrvStartTick.store(now, std::memory_order_relaxed);
                g_fastJoinSrvCycles.store(0, std::memory_order_relaxed);
                TurboLog("FastJoin [%s]: Local World SERVER Lua burst active on %p (GC=OFF, JIT=OFF->Interpreter).",
                         FastJoinModeName(g_cfg.fastjoin_mode), L);
                TryApplySqliteWalTurbo(L, g_sqliteWalServerL, "SERVER sv.db");
            } else if (g_cfg.enable_fast_boot &&
                       pLuaIface == g_menuLuaIface.load(std::memory_order_relaxed)) {
                // FastBoot v2: Zero-JIT + Zero-GC burst during initial Menu Lua bootstrap!
                uint64_t now = GetTickCount64();
                if (g_lua_gc) {
                    g_lua_gc(L, kLUA_GCSTOP, 0);
                    g_fastBootMenuGcDeferred.store(true, std::memory_order_release);
                }
                if (g_luaJIT_setmode) {
                    g_luaJIT_setmode(L, 0, kLUAJIT_MODE_ENGINE | kLUAJIT_MODE_OFF);
                    g_fastBootMenuJitDeferred.store(true, std::memory_order_release);
                }
                g_fastBootMenuStartTick.store(now, std::memory_order_relaxed);
                g_fastBootMenuCycles.store(0, std::memory_order_relaxed);
                TurboLog("FastBoot v2: Menu Lua boot burst active on %p (GC=OFF, JIT=OFF->Interpreter).", L);
                TryApplySqliteWalTurbo(L, g_sqliteWalMenuL, "MENU mn.db");
            }
        }
    }
    RefreshThreadPoolCount();
    ApplyEngineCVarsMainThread("LuaInit");
    return ret;
}

static std::atomic<void*> g_clientEntCacheInstalledL{nullptr};
static std::atomic<void*> g_clientFontDedupInstalledL{nullptr};
static std::atomic<void*> g_clientSpawnIconInstalledL{nullptr};
static std::atomic<void*> g_clientHudRtInstalledL{nullptr};
static int                g_lastPushedHudRtFlag = -1;

// 60Hz Offscreen RT 2D HUD Compositor (v6.0, live F11 toggle, OFF by default for 100% pure 240Hz HUD)
// When enabled via F11 or EnableHudRtCache=1: redraws HUDPaint hooks at 60Hz into an RGBA8888 RT
// and blits a single fullscreen quad at 240+Hz (3D camera stays full 240Hz; auto-refreshes full rate when cursor visible).
static void TryInstallAndSyncHudRtCompositor(void* L) {
    if (!L || !g_lua_gettop || !g_lua_settop || !g_luaL_loadstring || !g_lua_pcall) return;

    if (g_clientHudRtInstalledL.load(std::memory_order_relaxed) != L) {
        if (!g_cfg.enable_hud_rt_cache) return;
        int savedTop = g_lua_gettop(L);
        static const char* kHudRtScript =
            "if not (hook and hook.Call and render and render.PushRenderTarget and render.PopRenderTarget and render.Clear and "
            "  surface and surface.SetMaterial and surface.DrawTexturedRect and cam and cam.Start2D and "
            "  GetRenderTargetEx and CreateMaterial and RealTime and ScrW and ScrH and vgui) then return '0' end "
            "if _G.__gt_hudrt_ok then return '1' end "
            "_G.__gt_hudrt_ok = true "
            "_G.__gt_hud60 = false "
            "local origCall = hook.Call "
            "local rt, rtMat, rtW, rtH = nil, nil, 0, 0 "
            "local lastDraw = 0 "
            "local inPass = false "
            "local rPush, rPop, rClear = render.PushRenderTarget, render.PopRenderTarget, render.Clear "
            "local rOvrBlend = render.OverrideBlend "
            "local cStart, cEnd = cam.Start2D, cam.End2D "
            "local sSetCol, sSetMat, sRect = surface.SetDrawColor, surface.SetMaterial, surface.DrawTexturedRect "
            "local rTime, scrW, scrH, curVis = RealTime, ScrW, ScrH, vgui.CursorVisible "
            "local function ensureRt(w, h) "
            "  if rt and rtW == w and rtH == h then return true end "
            "  local name = '__gt_hudrt_' .. w .. 'x' .. h "
            "  rt = GetRenderTargetEx(name, w, h, RT_SIZE_NO_CHANGE or 1, MATERIAL_RT_DEPTH_NONE or 2, 16, 0, IMAGE_FORMAT_RGBA8888 or 0) "
            "  if not rt then return false end "
            "  rtMat = CreateMaterial(name .. '_m', 'UnlitGeneric', { "
            "    ['$basetexture'] = rt:GetName(), ['$translucent'] = '1', "
            "    ['$vertexalpha'] = '1', ['$vertexcolor'] = '1', ['$ignorez'] = '1' "
            "  }) "
            "  rtW, rtH, lastDraw = w, h, 0 "
            "  return rtMat ~= nil "
            "end "
            "hook.Call = function(ev, gm, ...) "
            "  if ev ~= 'HUDPaint' or not _G.__gt_hud60 or inPass then "
            "    return origCall(ev, gm, ...) "
            "  end "
            "  local w, h = scrW(), scrH() "
            "  if w <= 0 or h <= 0 or not ensureRt(w, h) then "
            "    return origCall(ev, gm, ...) "
            "  end "
            "  local now = rTime() "
            "  if (now - lastDraw) >= 0.0165 or lastDraw == 0 or (curVis and curVis()) then "
            "    lastDraw = now "
            "    inPass = true "
            "    rPush(rt) "
            "    rClear(0, 0, 0, 0, false, false) "
            "    if rOvrBlend then "
            "      rOvrBlend(true, BLEND_SRC_ALPHA or 4, BLEND_ONE_MINUS_SRC_ALPHA or 5, BLENDFUNC_ADD or 0, BLEND_ONE or 1, BLEND_ONE_MINUS_SRC_ALPHA or 5, BLENDFUNC_ADD or 0) "
            "    end "
            "    cStart() "
            "    local ok, err = pcall(origCall, ev, gm, ...) "
            "    cEnd() "
            "    if rOvrBlend then rOvrBlend(false) end "
            "    rPop() "
            "    inPass = false "
            "    if not ok and ErrorNoHalt then ErrorNoHalt('[GModTurbo HUD60] ' .. tostring(err) .. '\\n') end "
            "  end "
            "  sSetCol(255, 255, 255, 255) "
            "  sSetMat(rtMat) "
            "  sRect(0, 0, w, h) "
            "end "
            "return '1'";
        if (g_luaL_loadstring(L, kHudRtScript) == 0 && g_lua_pcall(L, 0, 1, 0) == 0) {
            const char* ok = g_lua_tolstring ? g_lua_tolstring(L, -1, nullptr) : nullptr;
            if (ok && ok[0] == '1') {
                g_clientHudRtInstalledL.store(L, std::memory_order_release);
                g_lastPushedHudRtFlag = -1;
                TurboLog("LuaTurbo v6.0: Installed 60Hz Offscreen RT HUD Compositor (live F11 toggle, currently %s) on CLIENT %p.",
                         g_cfg.enable_hud_rt_cache ? "ON" : "OFF", L);
            }
        }
        g_lua_settop(L, savedTop);
    }

    if (g_clientHudRtInstalledL.load(std::memory_order_relaxed) == L) {
        int want = g_cfg.enable_hud_rt_cache ? 1 : 0;
        if (want != g_lastPushedHudRtFlag) {
            int savedTop = g_lua_gettop(L);
            const char* cmd = want ? "_G.__gt_hud60 = true" : "_G.__gt_hud60 = false";
            if (g_luaL_loadstring(L, cmd) == 0 && g_lua_pcall(L, 0, 0, 0) == 0) {
                g_lastPushedHudRtFlag = want;
            }
            g_lua_settop(L, savedTop);
        }
    }
}

using FnPushClosure=void (*)(void*,int (*)(void*),int);
using FnPushString=void (*)(void*,const char*);
static FnPushClosure g_pushClosure=nullptr;
static FnPushString g_pushString=nullptr;
static std::atomic<void*> g_crcChecked{nullptr};
static std::atomic<uint64_t> g_crcBytes{0},g_crcBlocks{0},g_crcCalls{0},g_crcTicks{0};

static int AssetChecksum(void* L) {
    if (GetCurrentThreadId()!=g_mainThreadId || g_lua_gettop(L)!=1) return 0;
    size_t bytes=0;
    const char* s=g_lua_tolstring(L,1,&bytes);
    if (!s || bytes>asset_crc::limit) return 0;
    const auto start=frame::now();
    unsigned offloaded=0;
    const auto crc=asset_crc::checksum(reinterpret_cast<const unsigned char*>(s),bytes,
        EnginePatch_GetHiZWorkerCount(),offloaded);
    if (bytes>=4*asset_crc::block) {
        g_crcTicks.fetch_add(frame::now()-start,std::memory_order_relaxed);
        g_crcBytes.fetch_add(bytes,std::memory_order_relaxed);
        g_crcBlocks.fetch_add(offloaded,std::memory_order_relaxed);
        g_crcCalls.fetch_add(1,std::memory_order_relaxed);
    }
    char result[16];
    std::snprintf(result,sizeof(result),"%u",crc);
    g_pushString(L,result);
    return 1;
}

static void TryInstallAssetChecksum(void* L) {
    if (!g_cfg.parallel_scene || !g_pushClosure || !g_pushString || !g_lua_tolstring ||
        GetCurrentThreadId()!=g_mainThreadId || g_crcChecked.load()==L) return;
    static const char* kAssetChecksum =
        "local native = ... "
        "if not (util and util.CRC and string and string.char) then return 'wait' end "
        "local orig,kind,select = util.CRC,type,select "
        "local probe = 'GMAD' .. string.char(3,0,1,255,0,42) "
        "if orig('a')~='3904355907' or orig(probe)~=native(probe) then return 'stock' end "
        "util.CRC = function(...) "
        "  local s=... "
        "  if kind(s)=='string' and #s>=1048576 and #s<=67108864 and select('#',...)==1 then "
        "    local v=native(s) if v then return v end "
        "  end "
        "  return orig(...) "
        "end "
        "return 'active'";
    const int top=g_lua_gettop(L);
    bool retry=false,ok=false;
    if (!g_luaL_loadstring(L,kAssetChecksum)) {
        g_pushClosure(L,AssetChecksum,0);
        if (!g_lua_pcall(L,1,1,0)) {
            auto status=g_lua_tolstring(L,-1,nullptr);
            retry=status && !std::strcmp(status,"wait");
            ok=status && !std::strcmp(status,"active");
        }
    }
    g_lua_settop(L,top);
    if (!retry) {
        g_crcChecked.store(L);
        TurboLog("FastJoin | Asset CRC: %s",ok?"active":"stock");
    }
}

static void TryInstallClientLuaExtras(void* L) {
    if (!L || !g_lua_gettop || !g_lua_settop || !g_luaL_loadstring || !g_lua_pcall) return;

    TryInstallAssetChecksum(L);
    // 1. surface.CreateFont deduplicator + LuaJIT surface.GetTextSize L1 cache + static Material() cache
    //    Live DarkRP profiling showed 500,000+ surface.GetTextSize calls/sec burning 6.7% Main Thread
    //    in Lua->C++ FFI + UTF-8->UTF-16 conversion + CFontAmalgam scans!
    if (g_cfg.enable_font_dedup && g_clientFontDedupInstalledL.load(std::memory_order_relaxed) != L) {
        int savedTop = g_lua_gettop(L);
        static const char* kFontDedupScript =
            "if not (surface and surface.CreateFont) then return '0' end "
            "if surface.__gt_cf then return '1' end "
            "surface.__gt_cf = true "
            "local origCF = surface.CreateFont "
            "local seen = {} "
            "local tsCache = {} "
            "local tsCount = 0 "
            "local rawFont, curFont = nil, nil "
            "local lower = string.lower "
            "local fields = {'font','size','weight','blursize','scanlines','antialias','underline','italic','strikeout','symbol','rotary','shadow','additive','outline','extended'} "
            "surface.CreateFont = function(name, tbl) "
            "  if type(name) == 'string' and type(tbl) == 'table' then "
            "    local parts = {} "
            "    for i = 1, #fields do parts[i] = tostring(tbl[fields[i]]) end "
            "    local sig = table.concat(parts, '|') "
            "    if seen[name] == sig then return end "
            "    seen[name] = sig "
            "    tsCache[lower(name)] = nil "
            "  end "
            "  return origCF(name, tbl) "
            "end "
            "if surface.SetFont and surface.GetTextSize then "
            "  local origSF = surface.SetFont "
            "  local origGTS = surface.GetTextSize "
            "  if hook and hook.Add then "
            "    hook.Add('OnScreenSizeChanged', '__gt_ts_res', function() tsCache = {} tsCount = 0 end) "
            "  end "
            "  surface.SetFont = function(f) "
            "    origSF(f) "
            "    if f ~= rawFont then "
            "      rawFont = f "
            "      curFont = type(f) == 'string' and lower(f) or nil "
            "    end "
            "  end "
            "  surface.GetTextSize = function(txt) "
            "    if curFont and type(txt) == 'string' and #txt <= 160 then "
            "      local ft = tsCache[curFont] "
            "      if ft then "
            "        local hit = ft[txt] "
            "        if hit then return hit[1], hit[2] end "
            "      else "
            "        ft = {} "
            "        tsCache[curFont] = ft "
            "      end "
            "      local tw, th = origGTS(txt) "
            "      if tsCount > 16384 then tsCache = {} ft = {} tsCache[curFont] = ft tsCount = 0 end "
            "      ft[txt] = { tw, th } "
            "      tsCount = tsCount + 1 "
            "      return tw, th "
            "    end "
            "    return origGTS(txt) "
            "  end "
            "end "
            "if Material and not _G.__gt_mat_c then "
            "  _G.__gt_mat_c = true "
            "  local origMat = Material "
            "  local mCache, keys, cursor = {}, {}, 0 "
            "  if hook and hook.Add then "
            "    hook.Add('Shkola_StreamReady','__gt_stream_materials',function() "
            "      if cursor ~= 0 then mCache, keys, cursor = {}, {}, 0 end "
            "    end) "
            "  end "
            "  local clock = SysTime "
            "  local slow, peak, misses, hits = 0, 0, 0, 0 "
            "  local function loaded(t) "
            "    misses = misses + 1 "
            "    if t then local dt = clock()-t if dt > peak then peak = dt end if dt > .002 then slow = slow + 1 end end "
            "  end "
            "  local function finish(start, ...) loaded(start) return ... end "
            "  surface.__gt_mat_stats = function() "
            "    local r = string.format('staticHits=%d loads=%d over2ms=%d peakMs=%.3f', hits, misses, slow, peak*1000) "
            "    slow, peak, misses, hits = 0, 0, 0, 0 return r "
            "  end "
            "  local sub = string.sub "
            "  Material = function(path, params) "
            "    if type(path) == 'string' and #path > 0 and #path <= 160 then "
            "      local c1 = sub(path, 1, 1) "
            "      if c1 ~= '!' and sub(path, 1, 5) ~= 'data/' and sub(path, 1, 6) ~= '../dat' then "
            "        local k = params and (path .. '\\0' .. tostring(params)) or path "
            "        local hit = mCache[k] "
            "        if hit ~= nil then hits = hits + 1 return hit, 0 end "
            "        local start = clock and clock() "
            "        local mat, t = origMat(path, params) "
            "        loaded(start) "
            "        if mat ~= nil and not (mat.IsError and mat:IsError()) then "
            "          if mCache[k] == nil then "
            "            cursor = cursor % 2048 + 1 "
            "            local old = keys[cursor] "
            "            if old then mCache[old] = nil end "
            "            keys[cursor] = k "
            "          end "
            "          mCache[k] = mat "
            "        end "
            "        return mat, t "
            "      end "
            "    end "
            "    local start = clock and clock() "
            "    return finish(start, origMat(path, params)) "
            "  end "
            "end "
            "return '1'";
        if (g_luaL_loadstring(L, kFontDedupScript) == 0 && g_lua_pcall(L, 0, 1, 0) == 0) {
            const char* ok = g_lua_tolstring ? g_lua_tolstring(L, -1, nullptr) : nullptr;
            if (ok && ok[0] == '1') {
                g_clientFontDedupInstalledL.store(L, std::memory_order_release);
                TurboLog("LuaTurbo v6.0: Installed CreateFont dedup + LuaJIT GetTextSize L1 + static Material() cache on CLIENT %p.", L);
            }
        }
        g_lua_settop(L, savedTop);
    }

    // 2. SpawnIcon:SetModel Frame-Budget Queue + Hidden DHTML Throttle (v4.4/v5.1)
    if (g_cfg.enable_spawnicon_throttle && g_clientSpawnIconInstalledL.load(std::memory_order_relaxed) != L) {
        int savedTop = g_lua_gettop(L);
        static const char* kSpawnIconScript =
            "if not (vgui and vgui.GetControlTable and FrameNumber and hook and hook.Add) then return '0' end "
            "local si = vgui.GetControlTable('SpawnIcon') "
            "if not (si and si.SetModel) then return '0' end "
            "if si.__gt_si then return '1' end "
            "si.__gt_si = true "
            "local curFrame, frameCnt, spent = -1, 0, 0 "
            "local clock = SysTime or os.clock "
            "local function refresh() "
            "  local f = FrameNumber() "
            "  if f ~= curFrame then curFrame = f frameCnt = 0 spent = 0 end "
            "end "
            "local q, qHead, qTail = {}, 1, 0 "
            "local isValid = IsValid "
            "hook.Add('Think', '__gt_si_drain', function() "
            "  if qHead > qTail then return end "
            "  refresh() "
            "  local start = clock() "
            "  local scanned = 0 "
            "  while qHead <= qTail and frameCnt < 8 and scanned < 32 and spent+clock()-start < 0.0004 do "
            "    scanned = scanned + 1 "
            "    local pnl = q[qHead] "
            "    q[qHead] = nil "
            "    qHead = qHead + 1 "
            "    if pnl and isValid(pnl) then "
            "      local pend = pnl.__gt_si_p "
            "      pnl.__gt_si_p = nil "
            "      if pend and isValid(pnl.Icon) then "
            "        pcall(pnl.Icon.SetModel, pnl.Icon, pend[1], pend[2], pend[3]) "
            "        frameCnt = frameCnt + 1 "
            "      end "
            "    end "
            "  end "
            "  spent = spent + (clock()-start) "
            "  if qHead > qTail then qHead = 1 qTail = 0 end "
            "end) "
            "si.SetModel = function(self, mdl, iSkin, BodyGroups) "
            "  if not mdl then return end "
            "  if self.SetModelName then self:SetModelName(mdl) end "
            "  if self.SetSkinID then self:SetSkinID(iSkin or 0) end "
            "  if type(BodyGroups) ~= 'string' or #BodyGroups ~= 9 then BodyGroups = '000000000' end "
            "  self.m_strBodyGroups = BodyGroups "
            "  if self.SetTooltip then "
            "    if iSkin and iSkin > 0 then self:SetTooltip(string.format('%s (Skin %i)', mdl, iSkin + 1)) "
            "    else self:SetTooltip(tostring(mdl)) end "
            "  end "
            "  refresh() "
            "  if frameCnt < 8 and spent < 0.0004 and qHead > qTail then "
            "    self.__gt_si_p = nil "
            "    frameCnt = frameCnt + 1 "
            "    local start = clock() "
            "    if isValid(self.Icon) then self.Icon:SetModel(mdl, iSkin, BodyGroups) end "
            "    spent = spent + (clock()-start) "
            "  else "
            "    local wasQueued = (self.__gt_si_p ~= nil) "
            "    self.__gt_si_p = { mdl, iSkin, BodyGroups } "
            "    if not wasQueued then "
            "      qTail = qTail + 1 "
            "      q[qTail] = self "
            "    end "
            "  end "
            "end "
            "local dt = vgui.GetControlTable('DHTML') "
            "if dt and dt.Think and not dt.__gt_th then "
            "  local origThink = dt.Think "
            "  dt.__gt_th = true "
            "  dt.Think = function(self) "
            "    if self.IsVisible and not self:IsVisible() then "
            "      local f = FrameNumber() "
            "      if (f % 8) ~= 0 then return end "
            "    end "
            "    return origThink(self) "
            "  end "
            "end "
            "return '1'";
        if (g_luaL_loadstring(L, kSpawnIconScript) == 0 && g_lua_pcall(L, 0, 1, 0) == 0) {
            const char* ok = g_lua_tolstring ? g_lua_tolstring(L, -1, nullptr) : nullptr;
            if (ok && ok[0] == '1') {
                g_clientSpawnIconInstalledL.store(L, std::memory_order_release);
                TurboLog("LuaTurbo v6.0: Installed SpawnIcon:SetModel frame-budget queue + hidden DHTML throttle on CLIENT %p.", L);
            }
        }
        g_lua_settop(L, savedTop);
    }
}

static void TryInstallClientLuaEntCache(void* L) {
    if (!L || !g_cfg.enable_lua_ent_cache) return;
    if (g_clientEntCacheInstalledL.load(std::memory_order_relaxed) == L) return;
    if (!g_lua_gettop || !g_lua_settop || !g_luaL_loadstring || !g_lua_pcall) return;

    int savedTop = g_lua_gettop(L);
    // Zero-_G-footprint event-invalidated caches for ents.GetAll(), player.GetAll(),
    // ents.FindByClass(), ents.FindByModel(), ents.FindByName() + 1-frame spatial
    // ents.FindInSphere()/FindInBox() + weak-key Entity:GetClass():
    //   - Live DarkRP callgraph profiling proved client.dll+0xCBBF0 (ents.FindByClass) ALONE
    //     consumed 11.0% of the entire Main Thread walking NextEnt + GetClassname every frame!
    //   - Event-invalidated instantly on OnEntityCreated / EntityRemoved / ClientsideModel /
    //     ents.CreateClientProp / ents.CreateClientside + 12-20 frame (~100ms) safety TTL
    //   - Installed inside FindAndRunScript immediately after includes/init.lua BEFORE any
    //     DarkRP addon caches `local FindByClass = ents.FindByClass` upvalues!
    static const char* kEntCacheScript =
        "if not (ents and ents.GetAll and player and player.GetAll and FrameNumber and hook and hook.Add) then return '0' end "
        "if _G.__gt_ent_ready then return '1' end "
        "local origEntsAll = ents.GetAll "
        "local origPlyAll = player.GetAll "
        "local origFindCls = ents.FindByClass "
        "local origFindMdl = ents.FindByModel "
        "local origFindNam = ents.FindByName "
        "local origFindSph = ents.FindInSphere "
        "local origFindBox = ents.FindInBox "
        "local floor, FrameNumber = math.floor, FrameNumber "
        "local eSnap, eFrame = nil, -1000 "
        "local pSnap, pFrame = nil, -1000 "
        "local fisMap, generation = {}, 0 "
        "local fibMap = {} "
        "local clsCache = setmetatable({}, { __mode = 'k' }) "
        "local lpCache, lpFrame = nil, -1000 "
        "local function inv(ent) "
        "  eFrame = -1000 pFrame = -1000 generation = generation + 1 "
        "  if ent ~= nil then "
        "    clsCache[ent] = nil "
        "    if ent == lpCache then lpCache = nil lpFrame = -1000 end "
        "  end "
        "end "
        "if LocalPlayer and IsValid then "
        "  local origLP = LocalPlayer "
        "  local isV = IsValid "
        "  LocalPlayer = function() "
        "    local f = FrameNumber() "
        "    if lpCache ~= nil and f >= lpFrame and (f - lpFrame) < 120 then return lpCache end "
        "    local p = origLP() "
        "    if p ~= nil and isV(p) then lpCache = p lpFrame = f end "
        "    return p "
        "  end "
        "end "
        "hook.Add('OnEntityCreated', '__gt_ec_1', inv) "
        "hook.Add('EntityRemoved', '__gt_ec_2', inv) "
        "if ClientsideModel then "
        "  local origCSM = ClientsideModel "
        "  ClientsideModel = function(...) inv() return origCSM(...) end "
        "end "
        "if ents.CreateClientProp then "
        "  local origCCP = ents.CreateClientProp "
        "  ents.CreateClientProp = function(...) inv() return origCCP(...) end "
        "end "
        "if ents.CreateClientside then "
        "  local origCCS = ents.CreateClientside "
        "  ents.CreateClientside = function(...) inv() return origCCS(...) end "
        "end "
        "local reserve = type(table.new) == 'function' and table.new "
        "local function shallowCopy(src) "
        "  local n = #src "
        "  if n == 0 then return {} end "
        "  local out = reserve and reserve(n, 0) or {} "
        "  for i = 1, n do out[i] = src[i] end "
        "  return out "
        "end "
        "ents.GetAll = function() "
        "  local f = FrameNumber() "
        "  if not eSnap or f < eFrame or (f - eFrame) >= 12 then "
        "    eSnap = origEntsAll() "
        "    eFrame = f "
        "  end "
        "  return shallowCopy(eSnap) "
        "end "
        "player.GetAll = function() "
        "  local f = FrameNumber() "
        "  if not pSnap or f < pFrame or (f - pFrame) >= 15 then "
        "    pSnap = origPlyAll() "
        "    pFrame = f "
        "  end "
        "  return shallowCopy(pSnap) "
        "end "
        // Expire keys independently and reuse bounded slots across invalidations.
        "local function cacheFind(find) "
        "  local map, ring, cursor = {}, {}, 0 "
        "  return function(key) "
        "    if type(key) ~= 'string' then return find(key) end "
        "    local f, gen = FrameNumber(), generation "
        "    local e = map[key] "
        "    if e and e.gen == gen and f >= e.frame and f - e.frame < 20 then return shallowCopy(e.list) end "
        "    local list = find(key) "
        "    e = map[key] "
        "    if not e then "
        "      cursor = cursor % 256 + 1 "
        "      e = ring[cursor] "
        "      if e then map[e.key] = nil else e = {} ring[cursor] = e end "
        "      e.key = key map[key] = e "
        "    end "
        "    e.list, e.frame, e.gen = list, f, gen "
        "    return shallowCopy(list) "
        "  end "
        "end "
        "if origFindCls then ents.FindByClass = cacheFind(origFindCls) end "
        "if origFindMdl then ents.FindByModel = cacheFind(origFindMdl) end "
        "if origFindNam then ents.FindByName = cacheFind(origFindNam) end "
        "if origFindSph then "
        "  ents.FindInSphere = function(pos, rad) "
        "    if not (pos and pos.x and type(rad) == 'number') then return origFindSph(pos, rad) end "
        "    local f = FrameNumber() "
        "    local x, y, z, r = pos.x, pos.y, pos.z, rad "
        "    local i = floor(x*31+y*17+z*7+r) % 64 + 1 "
        "    if i ~= i then return origFindSph(pos, rad) end "
        "    local e = fisMap[i] "
        "    if e and e.frame == f and e.gen == generation and e.x == x and e.y == y and e.z == z and e.r == r then "
        "      return shallowCopy(e.list) "
        "    end "
        "    local list = origFindSph(pos, rad) "
        "    if not e then e = {} fisMap[i] = e end "
        "    e.x, e.y, e.z, e.r = x, y, z, r "
        "    e.frame, e.gen, e.list = f, generation, list "
        "    return shallowCopy(list) "
        "  end "
        "end "
        "if origFindBox then "
        "  ents.FindInBox = function(v1, v2) "
        "    if not (v1 and v1.x and v2 and v2.x) then return origFindBox(v1, v2) end "
        "    local f = FrameNumber() "
        "    local x, y, z, a, b, c = v1.x, v1.y, v1.z, v2.x, v2.y, v2.z "
        "    local i = floor(x*31+y*17+z*7+a*13+b*5+c) % 64 + 1 "
        "    if i ~= i then return origFindBox(v1, v2) end "
        "    local e = fibMap[i] "
        "    if e and e.frame == f and e.gen == generation and e.x == x and e.y == y and e.z == z and e.a == a and e.b == b and e.c == c then "
        "      return shallowCopy(e.list) "
        "    end "
        "    local list = origFindBox(v1, v2) "
        "    if not e then e = {} fibMap[i] = e end "
        "    e.x, e.y, e.z, e.a, e.b, e.c = x, y, z, a, b, c "
        "    e.frame, e.gen, e.list = f, generation, list "
        "    return shallowCopy(list) "
        "  end "
        "end "
        "if FindMetaTable then "
        "  local em = FindMetaTable('Entity') "
        "  if em and em.GetClass and not em.__gt_gc then "
        "    local origGC = em.GetClass "
        "    local nullEnt = NULL "
        "    em.__gt_gc = true "
        "    em.GetClass = function(self) "
        "      local c = clsCache[self] "
        "      if c ~= nil then return c end "
        "      c = origGC(self) "
        "      if self ~= nullEnt and c and c ~= '' then clsCache[self] = c end "
        "      return c "
        "    end "
        "  end "
        "end "
        "local function protectViewModel() "
        "  local em = FindMetaTable and FindMetaTable('Entity') "
        "  if not (em and em.SetMaterial and NULL and debug and debug.getinfo) or em.__gt_medigun then return end "
        "  local swep = weapons and weapons.GetStored and weapons.GetStored('tf_weapon_medigun') "
        "  if not (swep or em.VapeOrigSetMaterial) then return end "
        "  local null, info = NULL, debug.getinfo "
        "  local function medigunCaller(di) "
        "    if not di then return false end "
        "    if swep and di.func and (di.func==swep.Holster or di.func==swep.Think or di.func==swep.Deploy) then return true end "
        "    local src = di.source or di.short_src or '' "
        "    return src:lower():sub(-21)=='tf_weapon_medigun.lua' "
        "  end "
        "  local set, duration = em.SetMaterial, em.SequenceDuration "
        "  em.SetMaterial = function(self,...) "
        "    if self==null and medigunCaller(info(2,'Sf')) then return end "
        "    return set(self,...) "
        "  end "
        "  if duration then "
        "    em.SequenceDuration = function(self,...) "
        "      if self==null and medigunCaller(info(2,'Sf')) then return 0 end "
        "      return duration(self,...) "
        "    end "
        "  end "
        "  em.__gt_medigun = true "
        "end "
        "hook.Add('InitPostEntity','__gt_viewmodel',protectViewModel) "
        "hook.Add('OnReloaded','__gt_viewmodel',protectViewModel) "
        "if timer and timer.Simple then timer.Simple(0,protectViewModel) end "
        "_G.__gt_ent_ready = true "
        "return '1'";

    if (g_luaL_loadstring(L, kEntCacheScript) == 0 && g_lua_pcall(L, 0, 1, 0) == 0) {
        const char* okStr = g_lua_tolstring ? g_lua_tolstring(L, -1, nullptr) : nullptr;
        if (okStr && okStr[0] == '1') {
            g_clientEntCacheInstalledL.store(L, std::memory_order_release);
            TurboLog("LuaTurbo v6.0: Installed pre-addon event-driven ents.GetAll/FindByClass/FindByModel/FindByName/FindInSphere/FindInBox + Entity:GetClass cache on CLIENT %p.", L);
        }
    }
    g_lua_settop(L, savedTop);
}

static void TryStartClientLuaHookProfiler(void* L) {
    if (!L || !g_lua_gettop || !g_lua_settop || !g_luaL_loadstring || !g_lua_pcall) return;
    int savedTop = g_lua_gettop(L);
    static const char* kHookProfScript =
        "if not (hook and hook.GetTable and hook.Add and SysTime and timer and timer.Simple and MsgN) then return end "
        "local events = {'HUDPaint','HUDPaintBackground','PostDrawOpaqueRenderables','PreDrawOpaqueRenderables',"
        "  'PostDrawTranslucentRenderables','Think','Tick','RenderScreenspaceEffects','PreDrawHalos','PostRenderVGUI'} "
        "local tbl = hook.GetTable() "
        "local origs, wraps, totals, counts, infos = {}, {}, {}, {}, {} "
        "local sys = SysTime "
        "local dgi = debug and debug.getinfo "
        "local hAdd = hook.Add "
        "for _, ev in ipairs(events) do "
        "  local et = tbl[ev] "
        "  if istable(et) then "
        "    origs[ev] = {} wraps[ev] = {} "
        "    for id, fn in pairs(et) do "
        "      if isfunction(fn) and id ~= '__gt_ec_1' and id ~= '__gt_ec_2' and id ~= '__gt_si_drain' and id ~= '__gt_ts_res' then "
        "        local key = ev .. ':' .. tostring(id) "
        "        origs[ev][id] = fn "
        "        totals[key] = 0 "
        "        counts[key] = 0 "
        "        if dgi then "
        "          local di = dgi(fn, 'Sl') "
        "          if di and di.short_src then infos[key] = di.short_src .. ':' .. tostring(di.linedefined or 0) end "
        "        end "
        "        local wf = function(...) "
        "          local t0 = sys() "
        "          local a,b,c,d,e,f = fn(...) "
        "          totals[key] = totals[key] + (sys() - t0) "
        "          counts[key] = counts[key] + 1 "
        "          return a,b,c,d,e,f "
        "        end "
        "        wraps[ev][id] = wf "
        "        pcall(hAdd, ev, id, wf) "
        "      end "
        "    end "
        "  end "
        "end "
        "local tStart = sys() "
        "timer.Simple(10, function() "
        "  local dt = math.max(sys() - tStart, 0.1) "
        "  local cur = hook.GetTable() "
        "  for ev, map in pairs(origs) do "
        "    local et = cur[ev] "
        "    if istable(et) then "
        "      for id, fn in pairs(map) do "
        "        if et[id] == wraps[ev][id] then pcall(hAdd, ev, id, fn) end "
        "      end "
        "    end "
        "  end "
        "  local list = {} "
        "  for k, t in pairs(totals) do "
        "    if t > 0.0005 then list[#list+1] = {k=k, ms=t*1000/dt, n=counts[k], src=infos[k] or '?'} end "
        "  end "
        "  table.sort(list, function(a,b) return a.ms > b.ms end) "
        "  MsgN('[CombatProf LUA HOOKS TOP-8 | ms/sec over ' .. string.format('%.1fs', dt) .. ']') "
        "  for i = 1, math.min(8, #list) do "
        "    local x = list[i] "
        "    MsgN(string.format('[CombatProf] #%d %.2f ms/s (%dx) %s [%s]', i, x.ms, x.n, x.k, x.src)) "
        "  end "
        "end)";

    if (g_luaL_loadstring(L, kHookProfScript) == 0) {
        if (g_lua_pcall(L, 0, 0, 0) != 0) {
            const char* err = g_lua_tolstring ? g_lua_tolstring(L, -1, nullptr) : "unknown";
            TurboLog("LuaHookProf: pcall error: %s", err ? err : "null");
        } else {
            TurboLog("LuaHookProf: Armed 10s Client Lua Hook Profiler on %p.", L);
        }
    }
    g_lua_settop(L, savedTop);
}

// Verified CLuaInterface::Cycle (vtable[57]) — called once per frame strictly on Main Thread!
// ---------------------------------------------------------------------------
// v6.1 Spike Catcher: hitch-triggered main-thread stack sampler
//   The client CLuaInterface::Cycle marks every main-thread frame boundary. A background thread on
//   the BG cores polls that marker once per millisecond (one atomic load, no suspends). Only when the
//   current frame has been running longer than ~40% of SpikeThresholdMs does it start suspending the
//   main thread at ~1 kHz and unwinding its x64 stack. When the frame finally ends and it crossed the
//   threshold, the dominant native call chains are logged; the main thread then appends the slowest
//   Lua hook events of that frame (recorded by the post-spawn hook.Call wrapper below).
//   Unwinding uses our own cached .pdata tables + RtlVirtualUnwind (no loader / inverted-table locks
//   are taken while the main thread is suspended, so the sampler cannot deadlock the game).
// ---------------------------------------------------------------------------

static std::atomic<bool>     g_spkThreadStarted{false};
static std::atomic<uint64_t> g_spkLuaFetchReq{0};
static std::atomic<uint64_t> g_spkCount{0};
static std::atomic<uint64_t> g_spkWorstUs{0};
static std::mutex            g_spkSummaryMtx;
static std::unordered_map<std::string, uint32_t> g_spkSummaryTop;   // dominant top frame per spike -> count

static bool SpikeCatcher_IsArmed() {
    if (!g_cfg.enable_spike_catcher) return false;
    if (!g_inGameClientActive.load(std::memory_order_relaxed)) return false;
    if (FastJoin_IsInProgress()) return false;
    return g_worldStartQpc.load(std::memory_order_acquire)>0;
}

struct SpkModule {
    uintptr_t base = 0, end = 0;
    std::string name;
    bool isSys = false;
    const RUNTIME_FUNCTION* rf = nullptr;
    uint32_t rfCount = 0;
};

typedef LONG (NTAPI* FnNtQueryInformationThread_)(HANDLE, int, PVOID, ULONG, PULONG);
struct GtThreadBasicInfo {
    LONG      ExitStatus;
    PVOID     TebBaseAddress;
    HANDLE    UniqueProcess;
    HANDLE    UniqueThread;
    ULONG_PTR AffinityMask;
    LONG      Priority;
    LONG      BasePriority;
};

#include "boot_profile.h"

static void SpikeCatcher_ThreadProc() {
    if (g_topo.bgMask != 0) SetThreadAffinityMask(GetCurrentThread(), g_topo.bgMask);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    HANDLE hMain = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, g_mainThreadId);
    if (!hMain) {
        TurboLog("SpikeCatcher v6.1: OpenThread(main) failed (err=%lu), disabled.", GetLastError());
        TurboLogFlush();
        return;
    }

    // Main thread TEB -> NT_TIB StackBase (+0x08) / StackLimit (+0x10) for safe unwind bounds
    uintptr_t tebAddr = 0;
    if (auto fnNtQit = reinterpret_cast<FnNtQueryInformationThread_>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"))) {
        GtThreadBasicInfo tbi{};
        if (fnNtQit(hMain, 0 /*ThreadBasicInformation*/, &tbi, sizeof(tbi), nullptr) >= 0) {
            tebAddr = reinterpret_cast<uintptr_t>(tbi.TebBaseAddress);
        }
    }

    std::vector<SpkModule> mods;
    auto refreshMods = [&]() {
        std::vector<SpkModule> list;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
        if (snap == INVALID_HANDLE_VALUE) return;
        MODULEENTRY32 me{};
        me.dwSize = sizeof(me);
        if (Module32First(snap, &me)) {
            do {
                SpkModule m;
                m.base  = reinterpret_cast<uintptr_t>(me.modBaseAddr);
                m.end   = m.base + me.modBaseSize;
                m.name  = me.szModule;
                m.isSys = IsSystemWaitModuleName(me.szModule);
                auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m.base);
                if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
                    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(m.base + dos->e_lfanew);
                    if (nt->Signature == IMAGE_NT_SIGNATURE &&
                        nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
                        nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_EXCEPTION) {
                        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
                        if (dir.VirtualAddress && dir.Size >= sizeof(RUNTIME_FUNCTION)) {
                            m.rf      = reinterpret_cast<const RUNTIME_FUNCTION*>(m.base + dir.VirtualAddress);
                            m.rfCount = dir.Size / sizeof(RUNTIME_FUNCTION);
                        }
                    }
                }
                list.push_back(std::move(m));
            } while (Module32Next(snap, &me));
        }
        CloseHandle(snap);
        std::sort(list.begin(), list.end(), [](const SpkModule& a, const SpkModule& b) { return a.base < b.base; });
        mods.swap(list);
    };
    auto findMod = [&](uintptr_t ip) -> const SpkModule* {
        size_t lo = 0, hi = mods.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (ip < mods[mid].base) hi = mid;
            else if (ip >= mods[mid].end) lo = mid + 1;
            else return &mods[mid];
        }
        return nullptr;
    };
    auto lookupFn = [&](const SpkModule* m, uintptr_t ip) -> PRUNTIME_FUNCTION {
        if (!m || !m->rf || m->rfCount == 0) return nullptr;
        uint32_t rva = static_cast<uint32_t>(ip - m->base);
        size_t lo = 0, hi = m->rfCount;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            const RUNTIME_FUNCTION& f = m->rf[mid];
            if (rva < f.BeginAddress) hi = mid;
            else if (rva >= f.EndAddress) lo = mid + 1;
            else {
                const RUNTIME_FUNCTION* fe = &f;
                if (fe->UnwindData & 1) {
                    fe = reinterpret_cast<const RUNTIME_FUNCTION*>(m->base + (fe->UnwindData & ~1u));
                }
                return const_cast<PRUNTIME_FUNCTION>(fe);
            }
        }
        return nullptr;
    };

    refreshMods();
    uint64_t modsTick = GetTickCount64();

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);

    constexpr int    kChain      = 4;
    constexpr size_t kMaxSamples = 600;
    struct Sample { uintptr_t chain[kChain]; uint8_t n; bool inWait; bool jitTop; };
    std::vector<Sample> samples;
    samples.reserve(kMaxSamples);

    auto capture = [&](auto& s, int capacity, bool full) -> uintptr_t {
        uintptr_t stackBase = 0, stackLimit = 0;
        if (tebAddr) {
            stackBase  = *reinterpret_cast<volatile uintptr_t*>(tebAddr + 0x08);
            stackLimit = *reinterpret_cast<volatile uintptr_t*>(tebAddr + 0x10);
        }

        CONTEXT ctx{};
        if (SuspendThread(hMain) == (DWORD)-1) return uintptr_t(0);
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(hMain, &ctx)) {
            // Unwind while suspended (consistent stack). Only pure computation + reads inside the
            // main thread's [StackLimit, StackBase) range: no allocations, no locks, no logging.
            const SpkModule* top = findMod(static_cast<uintptr_t>(ctx.Rip));
            s.inWait = (top && top->isSys);
            s.jitTop = (top == nullptr);
            if (s.jitTop) {
                s.chain[s.n++] = static_cast<uintptr_t>(ctx.Rip);   // LuaJIT trace: no unwind info
            } else if (stackBase > stackLimit) {
                CONTEXT uc = ctx;
                for (int depth = 0; depth < 16 && s.n < capacity; ++depth) {
                    uintptr_t rip = static_cast<uintptr_t>(uc.Rip);
                    uintptr_t rsp = static_cast<uintptr_t>(uc.Rsp);
                    if (rip < 0x10000ULL || rsp < stackLimit || rsp + 0x100 > stackBase) break;
                    const SpkModule* m = findMod(rip);
                    if (!m) break;
                    if (full || !m->isSys) s.chain[s.n++] = rip;
                    PRUNTIME_FUNCTION fe = lookupFn(m, rip);
                    if (fe) {
                        PVOID hd = nullptr;
                        DWORD64 ef = 0;
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, static_cast<DWORD64>(m->base), uc.Rip, fe, &uc, &hd, &ef, nullptr);
                    } else {
                        uc.Rip = *reinterpret_cast<const DWORD64*>(rsp);
                        uc.Rsp = rsp + 8;
                    }
                }
            }
        }
        ResumeThread(hMain);
        return ctx.Rip;
    };

    if (g_cfg.boot_profiler) {
        RunBootProfile(hMain, capture, refreshMods, findMod);
        if (!g_cfg.enable_spike_catcher) { CloseHandle(hMain); return; }
    }

    // One bounded sample window per join. Include short frames, otherwise
    // the spike-only distribution systematically overstates slow paths.
    uint64_t profEpoch = 0, nextProbe = 0;
    unsigned probeCount = 0;
    std::unordered_map<std::string,unsigned> byModule;
    uint64_t curSeq = 0;
    int64_t  curStart = 0;
    uint64_t lastLogTick = 0;
    uint32_t suppressed = 0;

    TurboLog("SpikeCatcher v6.1: armed (threshold=%dms, sampler on BG mask=0x%llX, TEB=%p).",
             g_cfg.spike_threshold_ms, (unsigned long long)g_topo.bgMask, reinterpret_cast<void*>(tebAddr));
    TurboLogFlush();

    auto fmtAddr = [&](uintptr_t ip, char* out, size_t cap) {
        const SpkModule* m = findMod(ip);
        if (m) snprintf(out, cap, "%s+0x%X", m->name.c_str(), static_cast<uint32_t>((ip - m->base) & ~uintptr_t(0xF)));
        else   snprintf(out, cap, "<LuaJIT trace>");
    };

    while (g_running.load(std::memory_order_relaxed)) {
        if (!SpikeCatcher_IsArmed()) {
            samples.clear();
            curSeq = 0;
            lastLogTick=0;
            suppressed=0;
            Sleep(g_fastJoinInProgress.load() ? 1 : 25);
            continue;
        }
        Sleep(1);

        uint64_t seq   = g_spkFrameSeq.load(std::memory_order_acquire);
        int64_t  start = g_spkFrameStartQpc.load(std::memory_order_relaxed);
        const auto boundary=g_worldStartQpc.load();
        if (!boundary || start<boundary) continue;
        if (curStart<boundary) { curSeq=0; samples.clear(); }
        if (seq != curSeq) {
            if (curSeq != 0 && !samples.empty() && start > curStart) {
                double frameMs = double(start - curStart) * 1000.0 / double(freq.QuadPart);
                if (frameMs >= double(g_cfg.spike_threshold_ms) && frameMs < 3000.0) {
                    uint64_t id = g_spkCount.fetch_add(1, std::memory_order_relaxed) + 1;
                    uint64_t us = static_cast<uint64_t>(frameMs * 1000.0);
                    uint64_t prevWorst = g_spkWorstUs.load(std::memory_order_relaxed);
                    while (us > prevWorst && !g_spkWorstUs.compare_exchange_weak(prevWorst, us)) {}

                    std::unordered_map<std::string, uint32_t> byChain;
                    std::unordered_map<std::string, uint32_t> byTop;
                    char a0[96], a1[96], a2[96], key[320];
                    for (const Sample& s : samples) {
                        if (s.n == 0) continue;
                        fmtAddr(s.chain[0], a0, sizeof(a0));
                        if (s.n > 1) fmtAddr(s.chain[1], a1, sizeof(a1)); else a1[0] = 0;
                        if (s.n > 2) fmtAddr(s.chain[2], a2, sizeof(a2)); else a2[0] = 0;
                        snprintf(key, sizeof(key), "%s%s%s%s%s%s", s.inWait ? "wait@" : "", a0,
                                 a1[0] ? " <- " : "", a1, a2[0] ? " <- " : "", a2);
                        byChain[key]++;
                        byTop[a0]++;
                    }
                    std::vector<std::pair<std::string, uint32_t>> cv(byChain.begin(), byChain.end());
                    std::sort(cv.begin(), cv.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
                    std::string line;
                    for (size_t i = 0; i < cv.size() && i < 3; ++i) {
                        char tmp[400];
                        snprintf(tmp, sizeof(tmp), "%s%.0f%% %s", i ? " | " : "",
                                 100.0 * double(cv[i].second) / double(samples.size()), cv[i].first.c_str());
                        line += tmp;
                    }
                    if (!byTop.empty()) {
                        auto best = std::max_element(byTop.begin(), byTop.end(),
                                                     [](const auto& x, const auto& y) { return x.second < y.second; });
                        std::lock_guard<std::mutex> lk(g_spkSummaryMtx);
                        g_spkSummaryTop[best->first]++;
                    }

                    uint64_t nowTick = GetTickCount64();
                    if (nowTick - lastLogTick >= 1000ULL || curStart-boundary < 6*freq.QuadPart) {
                        TurboLog("[SpikeCatcher] #%llu frame %.1fms (thr %dms) | spawn+%.1fms | %zu samples%s | %s",
                                 (unsigned long long)id, frameMs, g_cfg.spike_threshold_ms,
                                 double(curStart-boundary)*1000./freq.QuadPart,samples.size(),
                                 suppressed ? " (+rate-limited)" : "", line.c_str());
                        lastLogTick = nowTick;
                        suppressed = 0;
                        g_spkLuaFetchReq.store(id, std::memory_order_release);
                    } else {
                        ++suppressed;
                    }
                }
            }
            curSeq = seq;
            curStart = start;
            samples.clear();
            continue;
        }

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        double ageMs = double(now.QuadPart - curStart) * 1000.0 / double(freq.QuadPart);
        double armMs = std::max(6.0, double(g_cfg.spike_threshold_ms) * 0.4);
        const uint64_t epoch = g_fastJoinSpawnedTick.load(std::memory_order_relaxed);
        const uint64_t tick = GetTickCount64();
        if (profEpoch != epoch) {
            profEpoch = epoch;
            nextProbe = epoch + 18000;
            probeCount = 0;
            byModule.clear();
        }
        bool probe = frame::enabled.load(std::memory_order_relaxed) && tick >= nextProbe &&
                     epoch && tick-epoch < 33000;
        if (probeCount && tick-epoch >= 33000) {
            std::vector<std::pair<std::string,unsigned>> ranked(byModule.begin(),byModule.end());
            std::sort(ranked.begin(),ranked.end(),[](const auto& a,const auto& b){return a.second>b.second;});
            std::string line;
            for (size_t i=0;i<ranked.size() && i<12;++i) {
                char buf[160];
                snprintf(buf,sizeof(buf)," %s=%.1f%%",ranked[i].first.c_str(),100.0*ranked[i].second/probeCount);
                line += buf;
            }
            TurboLog("MAIN | all frames samples=%u%s",probeCount,line.c_str());
            probeCount=0;
        }
        if (!probe && ageMs < armMs) {
            // Idle path: refresh module list occasionally while nothing is being sampled
            uint64_t t = GetTickCount64();
            if (t - modsTick >= 30000ULL) { refreshMods(); modsTick = t; }
            continue;
        }
        if (ageMs > 3000.0 || samples.size() >= kMaxSamples) continue;

        Sample s{};
        const auto topIp = capture(s, kChain, false);
        if (!topIp) continue;
        if (probe) {
            nextProbe = tick + 8 + (now.QuadPart % 7);
            if (topIp) {
                const auto* m = findMod(static_cast<uintptr_t>(topIp));
                ++byModule[m ? m->name : "unmapped"];
                ++probeCount;
            }
        }
        if (ageMs >= armMs) samples.push_back(s);
    }
    CloseHandle(hMain);
}

static void SpikeCatcher_StartOnce() {
    if ((!g_cfg.enable_spike_catcher && !g_cfg.boot_profiler) || g_spkThreadStarted.exchange(true, std::memory_order_acq_rel)) return;
    try {
        std::thread(SpikeCatcher_ThreadProc).detach();
    } catch (...) {
        g_spkThreadStarted.store(false, std::memory_order_release);
    }
}

// ---------------------------------------------------------------------------
// v6.1 Post-Spawn Client Extras (installed ~4s after the first world frame, after every addon loaded):
//   1. hook.Call wrapper that skips Pre/PostDraw{Opaque,Translucent}Renderables during the 3D skybox
//      pass (bDrawingSkybox == true). Most DarkRP 3D2D addons never check it and draw twice per frame.
//   2. The same wrapper records core frame events slower than 4 ms into a 48-entry ring with FrameNumber()
//      so Spike Catcher can name the Lua event behind a native spike.
//   3. Idle-frame util.PrecacheModel of DarkRP job / F4 entity / shipment / vehicle / food models
//      (one cold model per tick, skipped on frames slower than 20 ms, already-loaded models skipped).
//   The wrapper re-installs itself if a late addon replaces hook.Call.
// ---------------------------------------------------------------------------
static std::atomic<void*> g_clientPostSpawnExtrasL{nullptr};
static int                g_lastPushedSkySkipFlag = -1;
static uint64_t           g_postSpawnExtrasCheckTick = 0;
static uint64_t           g_spkLuaHandledId = 0;
static uint64_t           g_spkSummaryTick = 0;

static const char* kSpawnExtrasScript =
    "if _G.__gt_px_ok then return '1' end "
    "if not (hook and hook.Call and hook.Add and hook.Remove and SysTime and FrameNumber) then return '0' end "
    "_G.__gt_px_ok = true "
    "if _G.__gt_skysk == nil then _G.__gt_skysk = true end "
    "local SysTime, FrameNumber, fmt, tsort, tconcat = SysTime, FrameNumber, string.format, table.sort, table.concat "
    "local skyEv = { PostDrawTranslucentRenderables = true, PostDrawOpaqueRenderables = true, "
    "                PreDrawTranslucentRenderables = true, PreDrawOpaqueRenderables = true } "
    "local ring, ringN, ringCap = {}, 0, 48 "
    "local skipped, rewraps = 0, 0 "
    "local mine = setmetatable({}, { __mode = 'k' }) "
    "local select = select "
    "local timed = {Think=true, Tick=true, HUDPaint=true, PreRender=true, PostRender=true, RenderScene=true, PreDrawEffects=true, PostDrawEffects=true} "
    "local totals, since = {}, FrameNumber() "
    "local attempted, restore, probe = false, nil, {} "
    "local function sampleHandlers() "
    "  if not (hook.GetTable and timer and timer.Simple and rawget and rawset) then return end "
    "  local tbl = hook.GetTable() "
    "  if type(tbl) ~= 'table' then return end "
    "  local entries = {} "
    "  local function undo() "
    "    for _,e in ipairs(entries) do "
    "      if rawget(e[1],e[2]) == e[4] then rawset(e[1],e[2],e[3]) end "
    "    end "
    "    entries = {} restore = nil "
    "  end "
    "  timer.Simple(10,undo) restore = undo "
    "  local function measure(key,fn) "
    "    local function done(t,...) probe[key] = (probe[key] or 0) + (SysTime()-t) return ... end "
    "    return function(...) return done(SysTime(),fn(...)) end "
    "  end "
    "  for ev,et in pairs(tbl) do "
    "    if (timed[ev] or skyEv[ev] or ev=='RenderScreenspaceEffects' or ev=='PreDrawHalos') "
    "       and type(et)=='table' and not getmetatable(et) then "
    "      for id,fn in pairs(et) do "
    "        if type(id)=='string' and type(fn)=='function' and rawget(et,id)==fn then "
    "          local wrapper=measure(ev..'/'..string.sub(id,1,64),fn) "
    "          entries[#entries+1]={et,id,fn,wrapper} rawset(et,id,wrapper) "
    "        end "
    "      end "
    "    end "
    "  end "
    "end "
    "_G.__gt_frame_cost = function() "
    "  local f = FrameNumber() "
    "  local n = f - since "
    "  if restore then restore() end "
    "  if n <= 0 then since = f totals = {} probe = {} return '' end "
    "  local lines = {} "
    "  for name, t in pairs(totals) do lines[#lines+1] = fmt('%s=%.3f',name,t*1000/n) totals[name] = nil end "
    "  if next(probe) then "
    "    local order = {} for name in pairs(probe) do order[#order+1]=name end "
    "    tsort(order,function(a,b) return probe[a]>probe[b] end) "
    "    for i=1,math.min(6,#order) do local k=order[i] lines[#lines+1]=fmt('%s=%.3f',k,probe[k]*1000/n) end "
    "    probe={} "
    "  elseif #lines==0 and not attempted and n>=60 then "
    "    attempted=true pcall(sampleHandlers) "
    "  end "
    "  since = f "
    "  if #lines==0 then return fmt('frames=%d no observed calls',n) end "
    "  return fmt('frames=%d ',n) .. tconcat(lines,' ') "
    "end "
    "local function finish(ev, t0, ...) "
    "    local dt = SysTime() - t0 "
    "    totals[ev] = (totals[ev] or 0) + dt "
    "    if dt > 0.004 then "
    "      ringN = ringN % ringCap + 1 "
    "      local e = ring[ringN] "
    "      if e then e[1], e[2], e[3] = FrameNumber(), ev, dt else ring[ringN] = { FrameNumber(), ev, dt } end "
    "    end "
    "    return ... "
    "end "
    "local function wrap(orig) "
    "  local w = function(ev, gm, ...) "
    "    local pass = skyEv[ev] "
    "    if pass and _G.__gt_skysk and select(2, ...) == true then "
    "      skipped = skipped + 1 "
    "      return "
    "    end "
    "    if not (pass or timed[ev]) then return orig(ev, gm, ...) end "
    "    return finish(ev, SysTime(), orig(ev, gm, ...)) "
    "  end "
    "  mine[w] = true "
    "  return w "
    "end "
    "hook.Call = wrap(hook.Call) "
    "_G.__gt_px_check = function() "
    "  if hook and hook.Call and not mine[hook.Call] then hook.Call = wrap(hook.Call) rewraps = rewraps + 1 end "
    "end "
    "_G.__gt_spk_take = function() "
    "  local f = FrameNumber() "
    "  local agg, order = {}, {} "
    "  for i = 1, ringCap do "
    "    local e = ring[i] "
    "    if e and e[1] and f - e[1] <= 8 then "
    "      if not agg[e[2]] then agg[e[2]] = 0 order[#order + 1] = e[2] end "
    "      agg[e[2]] = agg[e[2]] + e[3] "
    "      e[1] = nil "
    "    end "
    "  end "
    "  tsort(order, function(a, b) return agg[a] > agg[b] end) "
    "  local out = {} "
    "  for i = 1, math.min(4, #order) do out[i] = fmt('%s %.1fms', order[i], agg[order[i]] * 1000) end "
    "  return tconcat(out, ', ') "
    "end "
    "_G.__gt_mdlpw_total, _G.__gt_mdlpw_done = 0, 0 "
    "if _G.__gt_mdlpw ~= false and util and util.PrecacheModel then "
    "  local list, seen = {}, {} "
    "  local function add(m) if type(m) == 'string' and m ~= '' and not seen[m] then seen[m] = true list[#list + 1] = m end end "
    "  local function addTbl(t) "
    "    if type(t) ~= 'table' then return end "
    "    for _, v in pairs(t) do "
    "      if type(v) == 'table' then "
    "        if type(v.model) == 'table' then for _, m in pairs(v.model) do add(m) end else add(v.model) end "
    "      end "
    "    end "
    "  end "
    "  addTbl(RPExtraTeams) addTbl(DarkRPEntities) addTbl(CustomShipments) addTbl(CustomVehicles) addTbl(FoodItems) "
    "  local isLoaded, precache, frameTime = util.IsModelLoaded, util.PrecacheModel, FrameTime "
    "  local i, n = 0, #list "
    "  local nextWarm, stable = SysTime()+10, 0 "
    "  local realFrame = RealFrameTime or frameTime "
    "  _G.__gt_mdlpw_total = n "
    "  if n > 0 then "
    "    hook.Add('Think', '__gt_mdl_prewarm', function() "
    "      if not realFrame or realFrame() > .008 then stable=0 return end "
    "      stable=stable+1 "
    "      if stable<12 or SysTime()<nextWarm then return end "
    "      local t0 = SysTime() "
    "      while i < n do "
    "        i = i + 1 "
    "        local m = list[i] "
    "        local stream = rawget(_G,'ShkolaStream') "
    "        local map = type(stream)=='table' and stream.byModel "
    "        local pack = type(map)=='table' and map[string.lower(m)] "
    "        local pending = type(pack)=='table' and pack.phase~='ready' and pack.phase~='off' "
    "        if not pending and not (isLoaded and isLoaded(m)) and file and file.Exists and file.Exists(m,'GAME') then "
    "          local ok=pcall(precache,m) "
    "          if ok then _G.__gt_mdlpw_done = _G.__gt_mdlpw_done + 1 end "
    "          local now=SysTime() nextWarm=now+math.max(.12,(now-t0)*80) stable=0 break "
    "        end "
    "        if SysTime() - t0 > 0.00025 then break end "
    "      end "
    "      if i >= n then hook.Remove('Think', '__gt_mdl_prewarm') end "
    "    end) "
    "  end "
    "end "
    "_G.__gt_px_stats = function() "
    "  return fmt('skyboxSkips=%d rewraps=%d modelPrewarm=%d/%d', skipped, rewraps, _G.__gt_mdlpw_done or 0, _G.__gt_mdlpw_total or 0) "
    "end "
    "return '1'";

static void TryRunPostSpawnExtras(void* L) {
    if (!L || !g_lua_gettop || !g_lua_settop || !g_luaL_loadstring || !g_lua_pcall || !g_lua_tolstring) return;
    uint64_t spawnTick = g_fastJoinSpawnedTick.load(std::memory_order_relaxed);
    if (spawnTick == 0 || FastJoin_IsInProgress()) return;
    uint64_t nowTick = GetTickCount64();
    if (!g_worldStartQpc.load()) return;

    // 1. One-time install per client lua_State
    if (g_clientPostSpawnExtrasL.load(std::memory_order_relaxed) != L) {
        int savedTop = g_lua_gettop(L);
        char pre[128];
        snprintf(pre, sizeof(pre), "_G.__gt_skysk = %s _G.__gt_mdlpw = %s",
                 g_cfg.skip_skybox_lua_pass ? "true" : "false", g_cfg.enable_model_prewarm ? "true" : "false");
        if (g_luaL_loadstring(L, pre) == 0) g_lua_pcall(L, 0, 0, 0);
        g_lua_settop(L, savedTop);
        if (g_luaL_loadstring(L, kSpawnExtrasScript) == 0 && g_lua_pcall(L, 0, 1, 0) == 0) {
            const char* ok = g_lua_tolstring(L, -1, nullptr);
            if (ok && ok[0] == '1') {
                g_clientPostSpawnExtrasL.store(L, std::memory_order_release);
                g_lastPushedSkySkipFlag = g_cfg.skip_skybox_lua_pass ? 1 : 0;
                g_postSpawnExtrasCheckTick = nowTick;
                g_spkSummaryTick = nowTick;
                TurboLog("LuaTurbo v6.1: Installed post-spawn hook.Call wrapper (SkyboxSkip=%d, SpikeLua ring) + ModelPrewarm=%d on CLIENT %p.",
                         g_cfg.skip_skybox_lua_pass ? 1 : 0, g_cfg.enable_model_prewarm ? 1 : 0, L);
            }
        } else {
            const char* err = g_lua_tolstring(L, -1, nullptr);
            TurboLog("LuaTurbo v6.1: post-spawn extras failed on %p: %s", L, err ? err : "unknown");
            g_clientPostSpawnExtrasL.store(L, std::memory_order_release);   // do not retry every frame
        }
        g_lua_settop(L, savedTop);
        return;
    }

    // 2. Live flag sync (Shift+F11 hot-reload)
    int wantSky = g_cfg.skip_skybox_lua_pass ? 1 : 0;
    if (wantSky != g_lastPushedSkySkipFlag) {
        int savedTop = g_lua_gettop(L);
        if (g_luaL_loadstring(L, wantSky ? "_G.__gt_skysk = true" : "_G.__gt_skysk = false") == 0 &&
            g_lua_pcall(L, 0, 0, 0) == 0) {
            g_lastPushedSkySkipFlag = wantSky;
        }
        g_lua_settop(L, savedTop);
    }

    // 3. Spike Catcher: name the Lua hook events behind the last logged native spike
    uint64_t req = g_spkLuaFetchReq.load(std::memory_order_acquire);
    if (req != 0 && req != g_spkLuaHandledId) {
        g_spkLuaHandledId = req;
        int savedTop = g_lua_gettop(L);
        if (g_luaL_loadstring(L, "return _G.__gt_spk_take and _G.__gt_spk_take() or ''") == 0 &&
            g_lua_pcall(L, 0, 1, 0) == 0) {
            const char* s = g_lua_tolstring(L, -1, nullptr);
            if (s && s[0]) {
                TurboLog("[SpikeCatcher] #%llu Lua hooks: %s", (unsigned long long)req, s);
            }
        }
        g_lua_settop(L, savedTop);
    }

    static uint64_t lastCosts = 0;
    if (frame::enabled.load(std::memory_order_relaxed) && nowTick-lastCosts >= 10000ULL) {
        lastCosts = nowTick;
        if (auto n=g_crcCalls.exchange(0))
            TurboLog("ASSETS | crcCalls=%llu bytes=%llu workerBlocks=%llu elapsedMs=%.3f",n,
                g_crcBytes.exchange(0),g_crcBlocks.exchange(0),
                g_crcTicks.exchange(0)*1000.0/double(g_qpcFreq.QuadPart));
        int top = g_lua_gettop(L);
        if (g_luaL_loadstring(L, "return surface and surface.__gt_mat_stats and surface.__gt_mat_stats() or ''") == 0 &&
            g_lua_pcall(L,0,1,0)==0) {
            const char* metrics=g_lua_tolstring(L,-1,nullptr);
            if (metrics && *metrics) TurboLog("MATERIAL | %.160s",metrics);
        }
        g_lua_settop(L,top);
        if (g_luaL_loadstring(L, "return _G.__gt_frame_cost and _G.__gt_frame_cost() or ''") == 0 &&
            g_lua_pcall(L, 0, 1, 0) == 0) {
            const char* result = g_lua_tolstring(L,-1,nullptr);
            if (result && *result) TurboLog("LUA | inclusive ms/frame %.768s",result);
        }
        g_lua_settop(L,top);
    }

    // 4. Every 2s: re-wrap hook.Call if a late addon replaced it
    if (nowTick - g_postSpawnExtrasCheckTick >= 2000ULL) {
        g_postSpawnExtrasCheckTick = nowTick;
        int savedTop = g_lua_gettop(L);
        if (g_luaL_loadstring(L, "if _G.__gt_px_check then _G.__gt_px_check() end") == 0) g_lua_pcall(L, 0, 0, 0);
        g_lua_settop(L, savedTop);
    }

    // 5. Every 60s: spike summary + Lua extras counters
    if (nowTick - g_spkSummaryTick >= 60000ULL) {
        g_spkSummaryTick = nowTick;
        std::string stats;
        int savedTop = g_lua_gettop(L);
        if (g_luaL_loadstring(L, "return _G.__gt_px_stats and _G.__gt_px_stats() or ''") == 0 &&
            g_lua_pcall(L, 0, 1, 0) == 0) {
            const char* s = g_lua_tolstring(L, -1, nullptr);
            if (s) stats = s;
        }
        g_lua_settop(L, savedTop);

        std::string top;
        {
            std::lock_guard<std::mutex> lk(g_spkSummaryMtx);
            std::vector<std::pair<std::string, uint32_t>> v(g_spkSummaryTop.begin(), g_spkSummaryTop.end());
            std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
            for (size_t i = 0; i < v.size() && i < 5; ++i) {
                char tmp[160];
                snprintf(tmp, sizeof(tmp), "%s%s x%u", i ? ", " : "", v[i].first.c_str(), v[i].second);
                top += tmp;
            }
        }
        TurboLog("[SpikeCatcher] session: %llu spikes >= %dms (worst %.1fms) | top: %s | %s",
                 (unsigned long long)g_spkCount.load(std::memory_order_relaxed), g_cfg.spike_threshold_ms,
                 double(g_spkWorstUs.load(std::memory_order_relaxed)) / 1000.0,
                 top.empty() ? "-" : top.c_str(), stats.c_str());
    }
}

// Pass input as data. Addons own their argument completion callbacks.
static std::string consoleArguments(void* iface, const char* query) {
    if (!iface || !g_pushString || !g_lua_gettop || !g_lua_settop || !g_luaL_loadstring ||
        !g_lua_pcall || !g_lua_tolstring) return {};
    void* L = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(iface) + 8);
    if (!L) return {};
    int top = g_lua_gettop(L);
    std::string result;
    if (!g_luaL_loadstring(L, R"lua(
        local cmd, rest = (...):match("^(%S+)(%s.*)$")
        if not cmd or not concommand then return end
        local args = {}
        for word in rest:gmatch("%S+") do args[#args+1] = word end
        local options = concommand.AutoComplete(cmd, rest, args)
        if not options and file and file.Find then
            local map = cmd == "map" or cmd == "changelevel"
            if (map or cmd == "exec") and not rest:find("[/\\:*?]") and not rest:find("..", 1, true) then
                local prefix = rest:match("^%s*(.*)$")
                local mask = map and "maps/*.bsp" or "cfg/*.cfg"
                options = {}
                for _, name in ipairs(file.Find(mask, "GAME") or {}) do
                    if name:sub(1,#prefix):lower() == prefix:lower() then
                        options[#options+1] = cmd .. " " .. (map and name:sub(1,-5) or name)
                        if #options == 32 then break end
                    end
                end
            end
        end
        if type(options) == "table" then return table.concat(options, "\n", 1, math.min(#options, 32)) end
    )lua")) {
        g_pushString(L, query);
        if (!g_lua_pcall(L, 1, 1, 0)) {
            const char* value = g_lua_tolstring(L, -1, nullptr);
            if (value) result = value;
        }
    }
    g_lua_settop(L, top);
    return result;
}

static void Hook_LuaInterface_Cycle(void* pLuaIface) {
    // v6.1 Spike Catcher: mark the main-thread frame boundary (client state Cycle runs once per frame)
    if (pLuaIface && pLuaIface == g_clientLuaIface.load(std::memory_order_relaxed)) {
        LARGE_INTEGER q{};
        QueryPerformanceCounter(&q);
        g_spkFrameStartQpc.store(q.QuadPart, std::memory_order_relaxed);
        g_spkFrameSeq.fetch_add(1, std::memory_order_release);
    }

    // FastBoot v2: Inject MenuBoot deferred hooks BEFORE the very first timer.Simple(0) fires inside Cycle!
    if (pLuaIface && g_cfg.enable_fast_boot && pLuaIface == g_menuLuaIface.load(std::memory_order_relaxed)) {
        void* menuL = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pLuaIface) + 8);
        if (menuL) {
            MenuBootTurbo_OnPreCycle(menuL);
        }
    }

    const auto world=g_worldStartQpc.load(std::memory_order_acquire);
    const auto cycleStart=world && pLuaIface==g_clientLuaIface.load() && g_cfg.enable_spike_catcher
        ? g_spkFrameStartQpc.load() : 0;
    { frame::Scope timer(frame::Cycle); g_origLuaInterfaceCycle(pLuaIface); }
    if (g_cfg.modernConsole && pLuaIface &&
        (pLuaIface == g_menuLuaIface.load() || pLuaIface == g_clientLuaIface.load()))
        console::cycle(pLuaIface, pLuaIface == g_clientLuaIface.load(), consoleArguments);
    if (world && cycleStart>=world && g_qpcFreq.QuadPart>0 && cycleStart-world<6*g_qpcFreq.QuadPart) {
        LARGE_INTEGER end{};
        QueryPerformanceCounter(&end);
        const double ms=double(end.QuadPart-cycleStart)*1000./g_qpcFreq.QuadPart;
        if (ms>=g_cfg.spike_threshold_ms)
            TurboLog("[Spawn] client Lua cycle start=+%.2fms duration=%.2fms",
                     (cycleStart-world)*1000./g_qpcFreq.QuadPart,ms);
    }

    if (!pLuaIface || g_qpcFreq.QuadPart == 0) return;

    // 0. Server Browser + FastJoin Loading Screen Optimizer + Menu Boot Burst Restore (Menu state only!)
    if (pLuaIface == g_menuLuaIface.load(std::memory_order_relaxed)) {
        void* menuL = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pLuaIface) + 8);
        if (menuL) {
            TryApplySqliteWalTurbo(menuL, g_sqliteWalMenuL, "MENU mn.db");
            ServerBrowserTurbo_OnMenuCycle(menuL);
            if (!g_postBootCVarsApplied.load(std::memory_order_relaxed) && GetModuleHandleA("client.dll")) {
                if (!g_postBootCVarsApplied.exchange(true, std::memory_order_acq_rel)) {
                    ApplyEngineCVarsMainThread("PostBoot");
                }
            }
            if (g_fastBootMenuGcDeferred.load(std::memory_order_relaxed) || g_fastBootMenuJitDeferred.load(std::memory_order_relaxed)) {
                uint32_t mc = g_fastBootMenuCycles.fetch_add(1, std::memory_order_relaxed) + 1;
                uint64_t el = GetTickCount64() - g_fastBootMenuStartTick.load(std::memory_order_relaxed);
                if (mc >= 35 || el >= 2500ULL) {
                    if (g_fastBootMenuJitDeferred.exchange(false, std::memory_order_acq_rel) && g_luaJIT_setmode) {
                        g_luaJIT_setmode(menuL, 0, kLUAJIT_MODE_ENGINE | kLUAJIT_MODE_ON);
                    }
                    if (g_fastBootMenuGcDeferred.exchange(false, std::memory_order_acq_rel) && g_lua_gc) {
                        g_lua_gc(menuL, kLUA_GCRESTART, 0);
                    }
                    TurboLog("FastBoot v2: Restored Menu LuaJIT=ON + GC after %u frames (%.2fs).", mc, double(el) / 1000.0);
                }
            }
        }
    }

    // 0b. Local World SERVER Lua state (type=1): restore JIT+GC after server world finishes loading
    if (pLuaIface == g_serverLuaIface.load(std::memory_order_relaxed)) {
        void* srvL = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pLuaIface) + 8);
        if (srvL) TryApplySqliteWalTurbo(srvL, g_sqliteWalServerL, "SERVER sv.db");
        if (g_fastJoinSrvGcDeferred.load(std::memory_order_relaxed) || g_fastJoinSrvJitDeferred.load(std::memory_order_relaxed)) {
            uint32_t sc = g_fastJoinSrvCycles.fetch_add(1, std::memory_order_relaxed) + 1;
            uint64_t el = GetTickCount64() - g_fastJoinSrvStartTick.load(std::memory_order_relaxed);
            if (sc >= 45 || el >= 10000ULL) {
                void* L = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pLuaIface) + 8);
                if (L) {
                    if (g_fastJoinSrvJitDeferred.exchange(false, std::memory_order_acq_rel) && g_luaJIT_setmode) {
                        g_luaJIT_setmode(L, 0, kLUAJIT_MODE_ENGINE | kLUAJIT_MODE_ON);
                    }
                    if (g_fastJoinSrvGcDeferred.exchange(false, std::memory_order_acq_rel) && g_lua_gc) {
                        g_lua_gc(L, kLUA_GCRESTART, 0);
                    }
                } else {
                    g_fastJoinSrvJitDeferred.store(false, std::memory_order_release);
                    g_fastJoinSrvGcDeferred.store(false, std::memory_order_release);
                }
                TurboLog("FastJoin: Restored Local World SERVER LuaJIT=ON + GC after %u ticks (%.1fs).", sc, double(el) / 1000.0);
            }
        }
    }

    // 1. CLIENT Lua state: FastJoin JIT+GC Resume -> Frame-Budgeted Incremental GC + v4.1/v4.4 Lua Accelerators
    if (g_lua_gc && pLuaIface == g_clientLuaIface.load(std::memory_order_relaxed)) {
        void* clientL = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pLuaIface) + 8);
        static thread_local GcPacing pacing;
        if (clientL) {
            TryApplySqliteWalTurbo(clientL, g_sqliteWalClientL, "CLIENT cl.db");
            TryInstallClientLuaExtras(clientL);
            // Install ents.*/Entity:GetClass() caches EARLY during Starting Lua BEFORE DarkRP addons
            // capture `local ents_GetAll = ents.GetAll` / `local FindByClass = ents.FindByClass` upvalues!
            TryInstallClientLuaEntCache(clientL);
            TryInstallAndSyncHudRtCompositor(clientL);
            TryRunPostSpawnExtras(clientL);
        }
        if (clientL && !g_fastJoinGcDeferred.load(std::memory_order_relaxed)) {
            if (g_luaHookProfRequest.exchange(false, std::memory_order_acq_rel)) {
                TryStartClientLuaHookProfiler(clientL);
            }
        }
        if (g_fastJoinGcDeferred.load(std::memory_order_relaxed) || g_fastJoinJitDeferred.load(std::memory_order_relaxed)) {
            uint64_t spawnTick = g_fastJoinSpawnedTick.load(std::memory_order_relaxed);
            pacing = {};
            uint32_t cyc = (spawnTick > 0) ? (g_fastJoinClientCycles.fetch_add(1, std::memory_order_relaxed) + 1) : 0;
            uint64_t elapsedMs = GetTickCount64() - g_fastJoinGcStartTick.load(std::memory_order_relaxed);
            // Start compiling client loops on the first view. Restore automatic
            // GC separately so the two bursts do not start on the same frame.
            const bool timeout = elapsedMs >= 18000ULL;
            if (clientL && (cyc >= 1 || timeout) && g_luaJIT_setmode &&
                g_fastJoinJitDeferred.exchange(false,std::memory_order_acq_rel)) {
                if (g_joinHotLoops.exchange(false)) {
                    const bool ok=JoinLoopThreshold(clientL,false);
                    TurboLog("FastJoin | client JIT gameplay threshold restored=%d cycle=%u",int(ok),cyc);
                } else {
                    g_luaJIT_setmode(clientL,0,kLUAJIT_MODE_ENGINE | kLUAJIT_MODE_ON);
                    TurboLog("FastJoin: client JIT resumed at cycle %u.",cyc);
                }
            }
            if (clientL && (cyc >= 12 || timeout) &&
                g_fastJoinGcDeferred.exchange(false,std::memory_order_acq_rel)) {
                g_lua_gc(clientL,kLUA_GCRESTART,0);
                TurboLog("FastJoin: client automatic GC resumed at cycle %u.",cyc);
            }
            if (timeout && !spawnTick) FinishJoin(false);
        } else if (g_cfg.enable_frame_budget_gc) {
            frame::Scope timer(frame::Gc);
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const double dtMs = g_lastCycleQpc.QuadPart > 0
                ? (now.QuadPart - g_lastCycleQpc.QuadPart) * 1000.0 / g_qpcFreq.QuadPart
                : 16.0;
            g_lastCycleQpc = now;
            if (clientL && dtMs > 0.1 && dtMs < 60.0) {
                const auto plan = pacing.sample(clientL, g_lua_gc(clientL, kLUA_GCCOUNT, 0),
                                                dtMs < 14.0, g_cfg.luajit_gc_budget_us);
                const auto deadline = now.QuadPart + g_qpcFreq.QuadPart * plan.us / 1000000LL;
                int steps = 0;
                while (steps < plan.steps) {
                    ++steps;
                    if (g_lua_gc(clientL, kLUA_GCSTEP, plan.kb)) break;
                    LARGE_INTEGER cur{};
                    QueryPerformanceCounter(&cur);
                    if (cur.QuadPart >= deadline) break;
                }
                if (steps) g_stats.luajit_gc_steps.fetch_add(steps, std::memory_order_relaxed);
            } else if (!clientL || dtMs >= 60.0) {
                pacing = {};
            }
        } // end else if (enable_frame_budget_gc)
    }

    // 1b. Apply deferred CVar preset switches triggered from the F11 Control Menu or Post-Spawn safely on Main Thread
    if (g_pendingApplyCVars.exchange(false, std::memory_order_acq_rel)) {
        ApplyEngineCVarsMainThread("Menu/Spawn-Preset");
    }
    uint64_t reapplyAt = g_postSpawnCvarTick.load(std::memory_order_relaxed);
    if (reapplyAt != 0 && GetTickCount64() >= reapplyAt) {
        if (g_postSpawnCvarTick.exchange(0, std::memory_order_acq_rel) != 0) {
            ApplyEngineCVarsMainThread("PostSpawn-InitPostEntity");
        }
    }

    // 2. Main-Thread Hotkeys (F11 = Toggle Control Menu, Shift+F11 = Hot-Reload INI, Ctrl+F11 = Toggle Loading HUD)
    //    Zero conflict with stock GMod F1-F10 binds (F8=load quick, F10=quit) or Steam F12 screenshot!
    //    Guarded by foreground window check + 350ms debounce so it never double-fires across Menu/Client states.
    if (g_cfg.enable_hotkeys) {
        static uint32_t s_hotkeyPollDiv = 0;
        if ((++s_hotkeyPollDiv & 3u) == 0u) {
            bool f11 = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
            if (f11 && !g_prevF11Down) {
                uint64_t nowMs = GetTickCount64();
                if (nowMs - g_lastHotkeyTick >= 350) {
                    DWORD fgPid = 0;
                    HWND fg = GetForegroundWindow();
                    if (fg) GetWindowThreadProcessId(fg, &fgPid);
                    if (fgPid == GetCurrentProcessId()) {
                        g_lastHotkeyTick = nowMs;
                        bool ctrl  = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                        bool shift = (GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0;
                        bool alt   = (GetAsyncKeyState(VK_MENU)    & 0x8000) != 0;
                        if (alt) {
                            EnginePatch_StartCombatProfiler();
                        } else if (ctrl) {
                            bool next = !g_hud.pinned_visible.load(std::memory_order_relaxed);
                            g_hud.pinned_visible.store(next, std::memory_order_relaxed);
                            TurboConsoleMsg("[GModTurbo v6.1] Loading Telemetry HUD pin: %s (auto-shows during Workshop/Lua loading)",
                                            next ? "ON" : "OFF");
                        } else if (shift) {
                            EnginePatch_OnHotReloadMainThread();
                        } else {
                            TurboMenu_Toggle();
                            if (TurboMenu_IsOpen()) {
                                EnginePatch_PrintLiveStatus();
                            }
                        }
                    }
                }
            }
            g_prevF11Down = f11;
        }
    }
}

// Verified CLuaInterface::FindAndRunScript (vtable[97]):
//   Installs LuaJIT GetTextSize L1, Material() cache, and event-driven ents.FindByClass/GetAll caches
//   the EXACT moment includes/init.lua finishes — BEFORE a single DarkRP/server addon captures upvalues!
static bool Hook_LuaInterface_FindAndRunScript(void* pLuaIface, const char* filename, bool bRun, bool bShowErrors, const char* strType, bool bNoReturns) {
    static thread_local bool timing=false;
    const bool profile=!timing && g_fastJoinInProgress.load(std::memory_order_relaxed) &&
                       pLuaIface && pLuaIface==g_clientLuaIface.load(std::memory_order_relaxed);
    LARGE_INTEGER start{};
    if (profile) { timing=true; QueryPerformanceCounter(&start); }
    bool ret = g_origLuaInterfaceFindAndRunScript(pLuaIface, filename, bRun, bShowErrors, strType, bNoReturns);
    if (profile) {
        timing=false;
        LARGE_INTEGER end{},freq{};
        QueryPerformanceCounter(&end);
        QueryPerformanceFrequency(&freq);
        const uint64_t us=(end.QuadPart-start.QuadPart)*1000000ULL/freq.QuadPart;
        if (us>=100000 && g_cfg.enable_spike_catcher)
            TurboLog("[JoinGap] outer script %.2fms (inclusive)",us/1000.);
        g_joinScriptCalls.fetch_add(1);
        g_joinScriptUs.fetch_add(us);
        auto old=g_joinLongestUs.load();
        while (us>old && !g_joinLongestUs.compare_exchange_weak(old,us)) {}
    }
    if (pLuaIface && pLuaIface == g_clientLuaIface.load(std::memory_order_relaxed)) {
        void* clientL = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pLuaIface) + 8);
        if (clientL && (g_clientEntCacheInstalledL.load(std::memory_order_relaxed) != clientL ||
                        g_clientFontDedupInstalledL.load(std::memory_order_relaxed) != clientL)) {
            static thread_local bool s_inEarlyInstall = false;
            if (!s_inEarlyInstall) {
                s_inEarlyInstall = true;
                TryInstallClientLuaExtras(clientL);
                TryInstallClientLuaEntCache(clientL);
                s_inEarlyInstall = false;
            }
        }
    }
    return ret;
}

static void HookLuaInterfaceVTable(void* pLuaIface) {
    if (!pLuaIface || g_luaVTableHooked.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_luaHookMutex);
    if (g_luaVTableHooked.load(std::memory_order_relaxed)) return;

    void** vt = *reinterpret_cast<void***>(pLuaIface);
    if (!vt) return;

    // Verified in GMod x64 lua_shared.dll: [55]=Init, [57]=Cycle, [97]=FindAndRunScript
    DWORD oldProt = 0;
    if (VirtualProtect(&vt[55], sizeof(void*) * 3, PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origLuaInterfaceInit  = reinterpret_cast<FnLuaInterfaceInit>(vt[55]);
        g_origLuaInterfaceCycle = reinterpret_cast<FnLuaInterfaceCycle>(vt[57]);
        vt[55] = reinterpret_cast<void*>(Hook_LuaInterface_Init);
        vt[57] = reinterpret_cast<void*>(Hook_LuaInterface_Cycle);
        VirtualProtect(&vt[55], sizeof(void*) * 3, oldProt, &oldProt);

        DWORD oldProt97 = 0;
        if (vt[97] && VirtualProtect(&vt[97], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt97)) {
            g_origLuaInterfaceFindAndRunScript = reinterpret_cast<FnLuaInterfaceFindAndRunScript>(vt[97]);
            vt[97] = reinterpret_cast<void*>(Hook_LuaInterface_FindAndRunScript);
            VirtualProtect(&vt[97], sizeof(void*), oldProt97, &oldProt97);
        }

        g_luaVTableHooked.store(true, std::memory_order_release);
        TurboLog("LuaJIT Turbo: Hooked CLuaInterface::Init (vt[55]=%p), Cycle (vt[57]=%p) & FindAndRunScript (vt[97]=%p)",
                 g_origLuaInterfaceInit, g_origLuaInterfaceCycle, g_origLuaInterfaceFindAndRunScript);
    }
}

static void* Hook_CreateLuaInterface(void* pLuaShared, unsigned char stateType, bool renew) {
    void* iface = g_origCreateLuaInterface(pLuaShared, stateType, renew);
    if (iface) {
        if (stateType == 2) boot4::finish();
        if (g_cfg.boot_profiler && stateType == 2) BootMark(bootMenu);
        TurboLog("LuaJIT Turbo: CreateLuaInterface(type=%u, renew=%d) -> %p", stateType, renew ? 1 : 0, iface);
        if (stateType == 0) {
            g_startupScanOver.store(true, std::memory_order_release);
            g_clientLuaIface.store(iface, std::memory_order_release);
            g_inGameClientActive.store(true, std::memory_order_release);
        } else if (stateType == 1) {
            g_serverLuaIface.store(iface, std::memory_order_release);
        } else if (stateType == 2) {
            g_menuLuaIface.store(iface, std::memory_order_release);
        }
        HookLuaInterfaceVTable(iface);
    }
    return iface;
}

// ---------------------------------------------------------------------------
// FastDisconnect v4.3: Non-Blocking ILuaThreadedCall::Cancel() for client.dll
//   Root cause of 10+ second disconnect freezes on DarkRP servers:
//   During CLuaInterface::Shutdown(), GMod calls Cancel() (vt[3] on the
//   ILuaThreadedCall sub-vtable at offset +0x20) on every in-flight
//   CLuaCurlHTTPRequest (http.Fetch/Post) and CPlaySoundThread (sound.PlayURL).
//   Stock Cancel() calls Bootil::Threads::Thread::Join() -> WaitForSingleObject(INFINITE)
//   on the Main Thread until blocked/dead curl/BASS connections hit their 10s timeout!
//   Both destructors (~CLuaCurlHTTPRequest & ~CPlaySoundThread) are 100% pure
//   C++/libcurl/BASS cleanup with ZERO touches to lua_State/CLuaInterface/VGUI.
//   So we set the cancel flag immediately on Main Thread and offload Join()+delete
//   to a detached background thread -> disconnect returns to Main Menu in < 0.1s!
// ---------------------------------------------------------------------------
using FnThreadedCallCancel = void (*)(void* self);
static FnThreadedCallCancel g_origCurlHttpCancel  = nullptr;
static FnThreadedCallCancel g_origPlaySoundCancel = nullptr;
static std::atomic<bool>    g_fastDiscCallsHooked{false};
static std::mutex           g_fastDiscHookMtx;

static void** FindRttiVTableWithOffset(HMODULE hMod, const char* rttiName, uint32_t voff) {
    if (!hMod || !rttiName) return nullptr;
    auto* base = reinterpret_cast<const uint8_t*>(hMod);
    auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;

    size_t imgSize = nt->OptionalHeader.SizeOfImage;
    size_t nameLen = std::strlen(rttiName);
    const uint8_t* tdNamePtr = nullptr;
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections && !tdNamePtr; ++i, ++sec) {
        if (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        const uint8_t* sStart = base + sec->VirtualAddress;
        size_t sLen = sec->Misc.VirtualSize;
        if (sLen < nameLen + 1) continue;
        for (size_t off = 0; off + nameLen < sLen; ++off) {
            if (sStart[off] == '.' && sStart[off + 1] == '?' &&
                std::memcmp(sStart + off, rttiName, nameLen + 1) == 0) {
                tdNamePtr = sStart + off;
                break;
            }
        }
    }
    if (!tdNamePtr) return nullptr;

    uint32_t tdRva = static_cast<uint32_t>((tdNamePtr - base) - 16);
    uint32_t colPat[4] = { 1u, voff, 0u, tdRva };
    const uint8_t* colPtr = nullptr;
    sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections && !colPtr; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_READ) == 0 ||
            (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) continue;
        const uint8_t* sStart = base + sec->VirtualAddress;
        size_t sLen = sec->Misc.VirtualSize;
        for (size_t off = 0; off + 16 <= sLen; off += 4) {
            if (std::memcmp(sStart + off, colPat, 16) == 0) {
                colPtr = sStart + off;
                break;
            }
        }
    }
    if (!colPtr) return nullptr;

    uintptr_t colVa = reinterpret_cast<uintptr_t>(colPtr);
    uintptr_t bVa   = reinterpret_cast<uintptr_t>(base);
    sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_READ) == 0 ||
            (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) continue;
        const uint8_t* sStart = base + sec->VirtualAddress;
        size_t sLen = sec->Misc.VirtualSize;
        for (size_t off = 0; off + 16 <= sLen; off += 8) {
            uintptr_t v = *reinterpret_cast<const uintptr_t*>(sStart + off);
            if (v == colVa) {
                uintptr_t fn0 = *reinterpret_cast<const uintptr_t*>(sStart + off + 8);
                if (fn0 >= bVa && fn0 < bVa + imgSize) {
                    return reinterpret_cast<void**>(const_cast<uint8_t*>(sStart + off + 8));
                }
            }
        }
    }
    return nullptr;
}

static void Hook_CurlHttp_Cancel(void* self) {
    if (!g_origCurlHttpCancel) return;
    if (!self || !g_cfg.enable_fast_disconnect || !g_running.load(std::memory_order_acquire)) {
        g_origCurlHttpCancel(self);
        return;
    }
    // Mirror stock `xchg byte ptr [rcx + 0xa], 1` immediately so curl starts aborting right away
    __atomic_exchange_n(reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(self) + 0x0a), static_cast<uint8_t>(1), __ATOMIC_SEQ_CST);
    g_stats.fastdisconnect_async_cancels.fetch_add(1, std::memory_order_relaxed);
    FnThreadedCallCancel orig = g_origCurlHttpCancel;
    try {
        std::thread([orig, self]() { orig(self); }).detach();
    } catch (...) {
        orig(self);
    }
}

static void Hook_PlaySound_Cancel(void* self) {
    if (!g_origPlaySoundCancel) return;
    if (!self || !g_cfg.enable_fast_disconnect || !g_running.load(std::memory_order_acquire)) {
        g_origPlaySoundCancel(self);
        return;
    }
    // Signal Bootil::Threads::Thread m_bWantsToClose = 1 on base object (self - 0x20)
    uintptr_t baseObj = reinterpret_cast<uintptr_t>(self) - 0x20;
    *reinterpret_cast<volatile uint8_t*>(baseObj + 0x19) = 1;
    g_stats.fastdisconnect_async_cancels.fetch_add(1, std::memory_order_relaxed);
    FnThreadedCallCancel orig = g_origPlaySoundCancel;
    try {
        std::thread([orig, self]() { orig(self); }).detach();
    } catch (...) {
        orig(self);
    }
}

static void TryHookFastDisconnectThreadedCalls() {
    if (g_fastDiscCallsHooked.load(std::memory_order_acquire)) return;
    HMODULE hClient = GetModuleHandleA("client.dll");
    if (!hClient) return;

    std::lock_guard<std::mutex> lk(g_fastDiscHookMtx);
    if (g_fastDiscCallsHooked.load(std::memory_order_relaxed)) return;

    void** vtHttp  = FindRttiVTableWithOffset(hClient, ".?AVCLuaCurlHTTPRequest@@", 0x20);
    void** vtSound = FindRttiVTableWithOffset(hClient, ".?AVCPlaySoundThread@@", 0x20);
    int hooked = 0;

    if (vtHttp && vtHttp[3]) {
        DWORD oldProt = 0;
        if (VirtualProtect(&vtHttp[3], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
            g_origCurlHttpCancel = reinterpret_cast<FnThreadedCallCancel>(vtHttp[3]);
            vtHttp[3] = reinterpret_cast<void*>(&Hook_CurlHttp_Cancel);
            VirtualProtect(&vtHttp[3], sizeof(void*), oldProt, &oldProt);
            ++hooked;
        }
    }
    if (vtSound && vtSound[3]) {
        DWORD oldProt = 0;
        if (VirtualProtect(&vtSound[3], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
            g_origPlaySoundCancel = reinterpret_cast<FnThreadedCallCancel>(vtSound[3]);
            vtSound[3] = reinterpret_cast<void*>(&Hook_PlaySound_Cancel);
            VirtualProtect(&vtSound[3], sizeof(void*), oldProt, &oldProt);
            ++hooked;
        }
    }

    g_fastDiscCallsHooked.store(true, std::memory_order_release);
    if (hooked > 0) {
        TurboLog("FastDisconnect v6.0: Hooked %d ILuaThreadedCall::Cancel vtables (CLuaCurlHTTPRequest=%p, CPlaySoundThread=%p) -> 0ms async disconnect!",
                 hooked, reinterpret_cast<void*>(g_origCurlHttpCancel), reinterpret_cast<void*>(g_origPlaySoundCancel));
    }
}

// ---------------------------------------------------------------------------
// Console Spam Deduplicator (v4.4: GameUI.dll CConsolePanel IConsoleDisplayFunc vt[0])
//   In Source x64, Print (vt[1]) & DPrint (vt[2]) both tail-jump to ColorPrint (vt[0]).
//   Filtering noisy repeated engine/addon warnings BEFORE VGUI RichText rebuilds
//   eliminates Starting Lua & mid-combat console stalls while keeping all unique
//   output, user commands, and GModTurbo/CombatProf reports 100% intact!
// ---------------------------------------------------------------------------
using FnConsoleColorPrint = void (*)(void* self, const void* clr, const char* msg);
static FnConsoleColorPrint g_origConsoleColorPrint = nullptr;
static std::atomic<bool>   g_consoleDedupHooked{false};
static std::mutex          g_consoleDedupMtx;

struct ConsoleSpamSlot {
    uint64_t hash;
    uint64_t lastMs;
    uint32_t count;
};
static constexpr size_t kConsoleRingSize = 256;
static ConsoleSpamSlot  g_consoleRing[kConsoleRingSize];
static std::atomic_flag g_consoleRingLock = ATOMIC_FLAG_INIT;

static inline bool IsKnownNoisyConsoleLine(const char* msg) {
    static const char* const kPrefixes[] = {
        "Error! Flag \"",
        "Requesting texture value from var",
        "MDLCache: Failed load",
        "KeyValues Error:",
        "SOLID_VPHYSICS static prop",
        "Binding uncached material",
        "Vertex File for ",
        "Attempted to create unknown",
        "No such variable \"$",
        "Ignoring non-existent",
        "Too many indices",
        "Compact freed ",
        "Failed to load sound",
        "CSoundEmitterSystemBase",
        "Bogus pset",
        "Warning: Table ",
        "Material \"",
        "material \"",
        "Attemped to precache unknown",
        "Attempted to precache unknown",
    };
    for (const char* p : kPrefixes) {
        size_t n = std::strlen(p);
        if (std::strncmp(msg, p, n) == 0) return true;
    }
    return false;
}

static void Hook_ConsoleColorPrint(void* self, const void* clr, const char* msg) {
    if (!g_origConsoleColorPrint) return;
    if (!msg || !msg[0]) {
        g_origConsoleColorPrint(self, clr, msg);
        return;
    }

    // Mirror Lua Hook Profiler TOP-8 lines directly into gmod_turbo.log
    if (std::strncmp(msg, "[CombatProf LUA HOOKS", 21) == 0 || std::strncmp(msg, "[CombatProf] #", 14) == 0) {
        size_t n = std::strlen(msg);
        while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) --n;
        if (n > 0) TurboLog("%.*s", static_cast<int>(n), msg);
    }

    if (!g_cfg.enable_console_dedup) {
        g_origConsoleColorPrint(self, clr, msg);
        return;
    }

    // Never touch GModTurbo / CombatProf telemetry or short lines (< 12 chars)
    if (std::strncmp(msg, "[GModTurbo", 10) == 0 || std::strncmp(msg, "[CombatProf", 11) == 0) {
        g_origConsoleColorPrint(self, clr, msg);
        return;
    }

    size_t len = 0;
    uint64_t h = 14695981039346656037ULL;
    while (msg[len] != '\0' && len < 256) {
        h ^= static_cast<uint8_t>(msg[len]);
        h *= 1099511628211ULL;
        ++len;
    }

    if (len >= 12) {
        bool noisy = IsKnownNoisyConsoleLine(msg);
        if (noisy || len >= 24) {
            uint64_t now = GetTickCount64();
            size_t slot = static_cast<size_t>((h ^ (h >> 23)) & (kConsoleRingSize - 1));
            bool drop = false;
            while (g_consoleRingLock.test_and_set(std::memory_order_acquire)) {}
            ConsoleSpamSlot& e = g_consoleRing[slot];
            if (e.hash == h) {
                uint64_t dt = now - e.lastMs;
                if (noisy && dt < 5000ULL) {
                    e.count++;
                    drop = true;
                } else if (!noisy && dt < 2000ULL) {
                    if (++e.count > 3) drop = true;
                } else {
                    e.lastMs = now;
                    e.count = 1;
                }
            } else {
                e.hash = h;
                e.lastMs = now;
                e.count = 1;
            }
            g_consoleRingLock.clear(std::memory_order_release);
            if (drop) {
                g_stats.console_spam_filtered.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }

    g_origConsoleColorPrint(self, clr, msg);
}

static void TryHookConsoleSpamDedup() {
    if (!g_cfg.enable_console_dedup || g_consoleDedupHooked.load(std::memory_order_acquire)) return;
    HMODULE hGui = GetModuleHandleA("GameUI.dll");
    if (!hGui) return;

    std::lock_guard<std::mutex> lk(g_consoleDedupMtx);
    if (g_consoleDedupHooked.load(std::memory_order_relaxed)) return;

    // x86-64 beta: IConsoleDisplayFunc sub-vtable at +0x280; public win64: +0x210 (528)
    uint32_t voff = 0x280;
    void** vt = FindRttiVTableWithOffset(hGui, ".?AVCConsolePanel@vgui@@", voff);
    if (!vt || !vt[0]) {
        voff = 0x210;
        vt = FindRttiVTableWithOffset(hGui, ".?AVCConsolePanel@vgui@@", voff);
    }
    if (!vt || !vt[0]) {
        g_consoleDedupHooked.store(true, std::memory_order_release);
        return;
    }

    DWORD oldProt = 0;
    if (VirtualProtect(&vt[0], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origConsoleColorPrint = reinterpret_cast<FnConsoleColorPrint>(vt[0]);
        vt[0] = reinterpret_cast<void*>(&Hook_ConsoleColorPrint);
        VirtualProtect(&vt[0], sizeof(void*), oldProt, &oldProt);
        g_consoleDedupHooked.store(true, std::memory_order_release);
        if (g_cfg.boot_profiler) BootMark(bootGameUI);
        TurboLog("ConsoleTurbo v6.0: Hooked GameUI.dll CConsolePanel::ColorPrint (voff=0x%X, vt[0]=%p -> spam dedup active!).",
                 voff, reinterpret_cast<void*>(g_origConsoleColorPrint));
    }
}

// FastDisconnect v4.3: prepare Client lua_State before lua_close() destroys all objects.
// NOTE: NEVER invoke vgui.* / Source C++ bindings here! During CHLClient::LevelShutdown(),
// client.dll has ALREADY destroyed CClientVGUI / WorldPanel singletons before CloseLuaInterface(),
// so calling vgui.GetWorldPanel() here segfaults inside client.dll.
// Pure LuaJIT C API calls (luaJIT_setmode / lua_gc) are 100% self-contained and safe.
static void FastDisconnect_PrepareClientLuaClose(void* L) {
    if (!L || !g_cfg.enable_fast_disconnect) return;

    // 1. Stop LuaJIT from compiling new traces during Shutdown/__gc finalizers
    if (g_luaJIT_setmode) {
        g_luaJIT_setmode(L, 0, kLUAJIT_MODE_ENGINE | kLUAJIT_MODE_OFF);
    }

    // 2. Pause incremental GC sweeps right before lua_close() tears down the whole state at once
    if (g_lua_gc) {
        g_lua_gc(L, kLUA_GCSTOP, 0);
    }
}

static bool IsEngineHostShuttingDown() {
    static const uint8_t* s_pIsDown = nullptr;
    static bool s_searched = false;
    if (!s_searched) {
        s_searched = true;
        HMODULE hEng = GetModuleHandleA("engine.dll");
        if (hEng) {
            // Verified inside engine.dll Host_Shutdown (0x1c32f3..0x1c331c):
            //   80 3D xx xx xx xx 00   cmp byte ptr [rip + isdown], 0
            //   74 12                  je +0x12
            //   48 8D 0D xx xx xx xx   lea rcx, [rip + "recursive shutdown"]
            //   48 83 C4 28            add rsp, 0x28
            //   FF 25 xx xx xx xx      jmp Warning
            //   33 C9                  xor ecx, ecx
            static const int16_t kHostShutPat[] = {
                0x80, 0x3D, -1, -1, -1, -1, 0x00,
                0x74, 0x12,
                0x48, 0x8D, 0x0D, -1, -1, -1, -1,
                0x48, 0x83, 0xC4, 0x28,
                0x48, 0xFF, 0x25, -1, -1, -1, -1,
                0x33, 0xC9
            };
            uint8_t* hit = FindPatternInModule(hEng, kHostShutPat, sizeof(kHostShutPat) / sizeof(kHostShutPat[0]));
            if (hit) {
                int32_t disp = *reinterpret_cast<int32_t*>(hit + 2);
                s_pIsDown = hit + 7 + disp;
            }
        }
    }
    // If signature found, require isdown != 0 (protects against dev `menu_reload`!); if not found, still allow safe watchdog
    return s_pIsDown ? (*s_pIsDown != 0) : true;
}

static void Hook_CloseLuaInterface(void* pLuaShared, void* pLuaIface) {
    bool isClient = (pLuaIface && pLuaIface == g_clientLuaIface.load(std::memory_order_relaxed));
    bool isServer = (pLuaIface && pLuaIface == g_serverLuaIface.load(std::memory_order_relaxed));
    bool isMenu   = (pLuaIface && pLuaIface == g_menuLuaIface.load(std::memory_order_relaxed));
    if (isClient) {
        g_worldStartQpc.store(0);
        g_clientPostSpawnExtrasL.store(nullptr);
        g_clientLuaIface.store(nullptr, std::memory_order_release);
        g_clientEntCacheInstalledL.store(nullptr, std::memory_order_release);
        g_crcChecked.store(nullptr);
        g_clientFontDedupInstalledL.store(nullptr, std::memory_order_release);
        g_clientSpawnIconInstalledL.store(nullptr, std::memory_order_release);
        g_sqliteWalClientL.store(nullptr, std::memory_order_release);
        g_inGameClientActive.store(false, std::memory_order_release);
        g_lastDisconnectTickMs.store(GetTickCount64(), std::memory_order_release);
        g_hud.in_world.store(false, std::memory_order_release);
        g_hud.queue_remaining.store(0, std::memory_order_relaxed);
        g_hud.dl_active.store(0, std::memory_order_relaxed);
        g_hud.dl_pending.store(0, std::memory_order_relaxed);
        g_hud.lua_last_tick.store(0, std::memory_order_relaxed);
        g_hud.lua_spec_ready.store(0, std::memory_order_relaxed);
        g_hud.last_active_tick.store(0, std::memory_order_relaxed);

        if (g_cfg.enable_fast_disconnect) {
            // Immediately un-throttle Chromium subprocesses & libcef threads BEFORE DHTML panels tear down
            // and MainMenu Chromium repaints (fixes 5-10s disconnect IPC stall on DHTML-heavy DarkRP servers!)
            RestoreChromiumPriorityNow();
            void* L = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pLuaIface) + 8);
            FastDisconnect_PrepareClientLuaClose(L);
        }
        // A real disconnect ends debouncing even for joins under 12 seconds.
        if (g_fastJoinLuaInitTick.exchange(0)) {
            g_fastJoinInProgress.store(false);
            g_fastJoinConnectTick.store(0);
            g_fastJoinSpawnedTick.store(0);
            g_fastJoinLastPrewarmTick.store(0);
        }
        FileSystemTurbo_Invalidate();
        WorkshopTurbo_OnDisconnect();
    } else if (isServer) {
        g_serverLuaIface.store(nullptr, std::memory_order_release);
        g_sqliteWalServerL.store(nullptr, std::memory_order_release);
        if (g_cfg.enable_fast_disconnect) {
            void* L = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pLuaIface) + 8);
            if (L && g_luaJIT_setmode) g_luaJIT_setmode(L, 0, kLUAJIT_MODE_ENGINE | kLUAJIT_MODE_OFF);
            if (L && g_lua_gc)         g_lua_gc(L, kLUA_GCSTOP, 0);
        }
    } else if (isMenu) {
        g_menuLuaIface.store(nullptr, std::memory_order_release);
        g_sqliteWalMenuL.store(nullptr, std::memory_order_release);
    }

    LARGE_INTEGER freq{}, t0{}, t1{};
    uint64_t asyncBase = 0;
    if (isClient || isServer) {
        asyncBase = g_stats.fastdisconnect_async_cancels.load(std::memory_order_relaxed);
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
    }

    g_origCloseLuaInterface(pLuaShared, pLuaIface);

    if (isClient) {
        QueryPerformanceCounter(&t1);
        double ms = (freq.QuadPart > 0) ? double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart) : 0.0;
        uint64_t asyncOffloaded = g_stats.fastdisconnect_async_cancels.load(std::memory_order_relaxed) - asyncBase;
        g_stats.fastdisconnect_last_ms.store(ms, std::memory_order_relaxed);
        TurboLog("FastDisconnect: Client LuaInterface closed (%p) in %.0f ms (asyncCancelled=%llu, Chromium restored, returned to Menu).",
                 pLuaIface, ms, (unsigned long long)asyncOffloaded);
        TurboLogFlush();
    } else if (isServer) {
        QueryPerformanceCounter(&t1);
        double ms = (freq.QuadPart > 0) ? double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart) : 0.0;
        TurboLog("FastDisconnect: Server LuaInterface closed (%p) in %.0f ms.", pLuaIface, ms);
        TurboLogFlush();
    } else if (isMenu && g_cfg.enable_fast_quit && IsEngineHostShuttingDown()) {
        // Menu LuaInterface closing while engine.dll Host_Shutdown isdown==1:
        // Host_WriteConfiguration() has ALREADY saved config.cfg AND all Lua/SQLite states have cleanly closed!
        // Arm a 450ms clean-exit watchdog to skip 5-10s CefShutdown/SteamAPI_Shutdown/heap teardown hangs.
        TurboLog("FastQuit v6.0: Host_Shutdown verified & Menu Lua/config saved, arming 450ms clean-exit watchdog.");
        TurboLogFlush();
        try {
            std::thread([]() {
                Sleep(450);
                TerminateProcess(GetCurrentProcess(), 0);
            }).detach();
        } catch (...) {}
    }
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
    g_pushClosure     = reinterpret_cast<FnPushClosure>(GetProcAddress(hLua,"lua_pushcclosure"));
    g_pushString      = reinterpret_cast<FnPushString>(GetProcAddress(hLua,"lua_pushstring"));
    g_lua_tolstring   = reinterpret_cast<FnLuaToLString>(GetProcAddress(hLua, "lua_tolstring"));
    g_lua_gc          = reinterpret_cast<FnLuaGC>(GetProcAddress(hLua, "lua_gc"));
    g_luaJIT_setmode  = reinterpret_cast<FnLuaJITSetMode>(GetProcAddress(hLua, "luaJIT_setmode"));

    void** vt = *reinterpret_cast<void***>(pLuaShared);
    DWORD oldProt = 0;
    if (VirtualProtect(&vt[4], sizeof(void*) * 2, PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origCreateLuaInterface = reinterpret_cast<FnCreateLuaInterface>(vt[4]);
        g_origCloseLuaInterface  = reinterpret_cast<FnCloseLuaInterface>(vt[5]);
        vt[4] = reinterpret_cast<void*>(Hook_CreateLuaInterface);
        vt[5] = reinterpret_cast<void*>(Hook_CloseLuaInterface);
        VirtualProtect(&vt[4], sizeof(void*) * 2, oldProt, &oldProt);
        g_luaSharedHooked.store(true, std::memory_order_release);
        TurboLog("LuaJIT Turbo: Hooked CLuaShared::Create (vtable[4]) & Close (vtable[5])");
    }

    auto fnGetIface = reinterpret_cast<FnGetLuaInterface>(vt[6]);
    for (unsigned char t = 0; t <= 2; ++t) {
        void* existing = fnGetIface(pLuaShared, t);
        if (existing) {
            if (t == 0) {
                g_startupScanOver.store(true, std::memory_order_release);
                g_clientLuaIface.store(existing, std::memory_order_release);
                g_inGameClientActive.store(true, std::memory_order_release);
            } else if (t == 2) {
                g_menuLuaIface.store(existing, std::memory_order_release);
            }
            HookLuaInterfaceVTable(existing);
        }
    }
}

// ---------------------------------------------------------------------------
// 4. Background Watcher: One-Shot Thread Affinity Sweep + Chromium Subprocess Demotion
//    (v5.0.1 Anti-Stutter Fix: tune each TID ONCE so we never migrate cores or spam
//     global kernel snapshots every 2s; NEVER elevate DXVK shader compilers onto P-cores!)
// ---------------------------------------------------------------------------
static std::unordered_set<DWORD> g_tunedWorkerTids;
static std::unordered_set<DWORD> g_tunedCefTids;
static uint32_t                  g_nextWorkerSlot = 0;
static uint32_t                  g_nextSubmitSlot = 0;
static bool                      g_prevDemoteCefState = false;

// Set a preference rather than starving a busy queue on a fixed mask.
// The OS can borrow other cores if several Source workers become ready at once.
static void ScheduleRenderWorker(HANDLE thread, bool submit) {
    const unsigned cores = std::min(64u, g_topo.pCorePhysicalCount);
    const unsigned index = submit ? g_nextSubmitSlot++ : g_nextWorkerSlot++;
    if (material::queueMode(g_cfg.queued_materials && g_cfg.enable_cvar_enforcer,
            g_stats.dxvk_active.load(std::memory_order_relaxed), cores) != 2) {
        if (g_topo.workerPCoreMask) SetThreadAffinityMask(thread, g_topo.workerPCoreMask);
    }
    if (cores) {
        const auto slot = material::workerSlot(cores, index, submit);
        SetThreadIdealProcessor(thread, g_topo.pCorePrimaryCpus[slot]);
    }
}

static void SweepThreadsAndSubprocesses() {
    DWORD myPid = GetCurrentProcessId();
    // FastBoot Smart Scheduling: keep Chromium/CEF on full P-cores during startup AND after disconnect!
    // Only demote Chromium/DHTML to E-cores + BELOW_NORMAL while actively in-game (CLIENT state active).
    bool demoteCefNow = g_cfg.demote_chromium_subprocesses && g_inGameClientActive.load(std::memory_order_relaxed);
    if (demoteCefNow != g_prevDemoteCefState) {
        g_tunedCefTids.clear();
        g_prevDemoteCefState = demoteCefNow;
    }

    if (demoteCefNow) {
        g_cefDemotedActive.store(true, std::memory_order_release);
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
                            if (g_cfg.enable_hybrid_affinity && g_topo.bgMask != 0) {
                                SetProcessAffinityMask(hChild, g_topo.bgMask);
                            }
                            CloseHandle(hChild);
                        }
                    }
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
    } else if (g_cefDemotedActive.load(std::memory_order_relaxed)) {
        RestoreChromiumPriorityNow();
    }

    if (!g_cfg.enable_hybrid_affinity) return;

    static FnNtQueryInfoThread fnNtQueryThread = reinterpret_cast<FnNtQueryInfoThread>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    if (!fnNtQueryThread) return;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    if (g_tunedWorkerTids.size() > 512) g_tunedWorkerTids.clear();
    if (g_tunedCefTids.size() > 512)    g_tunedCefTids.clear();

    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    DWORD renderTid = g_renderThreadId.load(std::memory_order_relaxed);
    DWORD myTid     = GetCurrentThreadId();

    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != myPid) continue;
            DWORD tid = te.th32ThreadID;
            if (tid == myTid || tid == g_mainThreadId || (renderTid != 0 && tid == renderTid)) continue;
            if (g_tunedWorkerTids.find(tid) != g_tunedWorkerTids.end()) continue;
            if (g_tunedCefTids.find(tid) != g_tunedCefTids.end()) continue;

            HANDLE hTh = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, FALSE, tid);
            if (!hTh) continue;

            uintptr_t startAddr = 0;
            if (fnNtQueryThread(hTh, kThreadQuerySetWin32StartAddress, &startAddr, sizeof(startAddr), nullptr) == 0 && startAddr != 0) {
                if ((demoteCefNow && (AddressInModule(startAddr, "libcef.dll") ||
                                      AddressInModule(startAddr, "html_chromium.dll") ||
                                      AddressInModule(startAddr, "chrome_elf.dll"))) ||
                    AddressInModule(startAddr, "bass.dll") ||
                    AddressInModule(startAddr, "vaudio_speex.dll")) {
                    if (g_topo.bgMask != 0) {
                        SetThreadAffinityMask(hTh, g_topo.bgMask);
                    }
                    SetThreadPriority(hTh, THREAD_PRIORITY_BELOW_NORMAL);
                    g_tunedCefTids.insert(tid);
                } else if (AddressInModule(startAddr, "d3d9_dxvk.dll")) {
                    // Keep background compilation away from latency-sensitive submission.
                    int curPrio = GetThreadPriority(hTh);
                    if (curPrio != THREAD_PRIORITY_ERROR_RETURN && curPrio < THREAD_PRIORITY_NORMAL) {
                        if (g_topo.bgMask != 0) SetThreadAffinityMask(hTh, g_topo.bgMask);
                    } else {
                        ScheduleRenderWorker(hTh, true);
                    }
                    g_tunedWorkerTids.insert(tid);
                } else if (AddressInModule(startAddr, "materialsystem.dll") ||
                           AddressInModule(startAddr, "vstdlib.dll") ||
                           AddressInModule(startAddr, "studiorender.dll")) {
                    ScheduleRenderWorker(hTh, false);
                    SetThreadPriority(hTh, THREAD_PRIORITY_ABOVE_NORMAL);
                    g_tunedWorkerTids.insert(tid);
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
    uint64_t startMs = GetTickCount64();
    bool prevInGame = false;
    while (g_running.load(std::memory_order_relaxed)) {
        FastBoot_TryHookStartupWorkshop();
        TryHookLuaShared();
        TryHookFastDisconnectThreadedCalls();
        TryHookConsoleSpamDedup();
        TryHookMaterialSystem();
        TryPatchShaderApiTransitionDedup();
        WorkshopTurbo_TryHook();
        FastDLTurbo_TryHook();
        RenderTurbo_TryHook();
        SurfaceTurbo_TryHook();
        FileSystemTurbo_TryHook();
        ServerBrowserTurbo_TryHook();

        if (boot4::recording && (GetTickCount64()-startMs>30000 || FastJoin_IsInProgress()))
            boot4::finish();
        if (boot4::pending.exchange(false)) {
            try { TurboLog("FastBoot v4 | recorded=%zu lookup hits=%u",boot4::save(g_moduleDir),boot4::hits.load()); }
            catch (...) { TurboLog("FastBoot v4 | manifest unavailable"); }
        }
        if (joinplan::recorder.ready()) {
            try {
                if (!joinplan::recorder.flush(joinplan::historyPath(joinplan::gameRoot(g_moduleDir))))
                    TurboLog("FastJoin | Could not save file list");
            } catch (...) {}
        }
        bool fastBootPhase = (GetTickCount64() - startMs) < 8000ULL;
        bool curInGame = g_inGameClientActive.load(std::memory_order_relaxed);
        bool stateChanged = (curInGame != prevInGame);
        prevInGame = curInGame;

        if (stateChanged || (!fastBootPhase && (tick % 24 == 0)) || (fastBootPhase && (tick % 80 == 0))) {
            SweepThreadsAndSubprocesses();
            RefreshThreadPoolCount();
        }
        // Flush buffered telemetry log asynchronously from this LOWEST-priority E-core thread (never from Present()!)
        if (!fastBootPhase && (tick % 8 == 0)) {
            TurboLogFlush();
        }
        ++tick;
        // 25ms rapid poll during first 8s of boot so SteamUGC vt[74]/vt[75] is ALWAYS hooked before menusystem!
        Sleep(fastBootPhase ? 25 : 500);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Lifecycle & Real 1% Low FPS Telemetry
// ---------------------------------------------------------------------------
static LARGE_INTEGER g_lastReportQpc{};
static LARGE_INTEGER g_lastFrameQpc{};
static uint64_t      g_prevFrames        = 0;
static uint64_t      g_prevDrawCalls     = 0;
static uint64_t      g_prevStateTotal    = 0;
static uint64_t      g_prevStateFiltered = 0;
static uint64_t      g_prevConstTotal    = 0;
static uint64_t      g_prevConstFiltered = 0;
static double        g_worstFrameMs      = 0.0;

static frame::Distribution g_samples;

void EnginePatch_Init() {
    frame::compare = std::wcsstr(GetCommandLineW(), L"-turboab") != nullptr;
    g_samples.ms.reserve(16384);
    TurboLog("Parallel scene | benchmark=%d", int(frame::compare));
    QueryPerformanceFrequency(&g_qpcFreq);
    QueryPerformanceCounter(&g_lastReportQpc);
    g_lastFrameQpc = g_lastReportQpc;

    g_mainThreadId = GetCurrentThreadId();
    frame::owner.store(g_mainThreadId);
    DetectCpuTopology();
    g_prewarmECoreMask = g_topo.eCoreMask;
    // Overlap file reads with the remaining engine setup and interface discovery.
    if (g_cfg.enable_fast_boot) {
        try { FastBoot_StartPrewarmAsync(); } catch (...) {}
    }

    if (g_cfg.high_process_priority) {
        SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
        DisableProcessPowerThrottling();
        TurboLog("Process priority set to HIGH_PRIORITY_CLASS (Windows EcoQoS power throttling disabled).");
    }

    if (g_cfg.timer_resolution_05ms) {
        timeBeginPeriod(1);
        auto fnNtTimer = reinterpret_cast<FnNtSetTimerResolution>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetTimerResolution"));
        if (fnNtTimer) {
            ULONG cur = 0;
            fnNtTimer(5000, TRUE, &cur);
            TurboLog("Windows timer resolution set to 0.5ms (current=%.2fms).", cur / 10000.0);
        }
    }

    PinThreadToPCores(g_mainThreadId, THREAD_PRIORITY_HIGHEST, 0);
    BoostCurrentThreadMmcss(2 /*AVRT_PRIORITY_CRITICAL*/, "Main Thread");
    PatchGlobalThreadPool();
    FastBoot_TryHookStartupWorkshop();
    TryHookLuaShared();
    TryHookFastDisconnectThreadedCalls();
    TryHookConsoleSpamDedup();
    TryHookMaterialSystem();
    TryPatchShaderApiTransitionDedup();
    WorkshopTurbo_TryHook();
    FastDLTurbo_TryHook();
    RenderTurbo_TryHook();
    SurfaceTurbo_TryHook();
    FileSystemTurbo_TryHook();
    ServerBrowserTurbo_TryHook();
    ApplyEngineCVarsMainThread("Startup");
    TurboLogFlush();

    g_running.store(true, std::memory_order_release);
    g_watcherThread = CreateThread(nullptr, 0, WatcherThreadProc, nullptr, 0, nullptr);
    SpikeCatcher_StartOnce();
}

void EnginePatch_OnPresent(DWORD renderThreadId) {
    if (renderThreadId != g_mainThreadId) {
        DWORD prevRender = g_renderThreadId.exchange(renderThreadId, std::memory_order_relaxed);
        if (prevRender != renderThreadId) {
            PinThreadToPCores(renderThreadId, THREAD_PRIORITY_ABOVE_NORMAL, 1);
            BoostCurrentThreadMmcss(1 /*AVRT_PRIORITY_HIGH*/, "Render Thread");
            TurboLog("Pinned dedicated Render Thread (TID=%lu) to fast-core slot #1 (mask=0x%llX).",
                     renderThreadId, (unsigned long long)g_topo.renderCoreMask);
        }
    }

    uint64_t frames = g_stats.frames.fetch_add(1, std::memory_order_relaxed) + 1;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    double dtMs = (double)(now.QuadPart - g_lastFrameQpc.QuadPart) * 1000.0 / (double)g_qpcFreq.QuadPart;
    static spawn::Clock worldClock;
    static uint64_t worldFrame=0;
    const auto boundary=g_worldStartQpc.load(std::memory_order_acquire);
    const auto span=worldClock.split(g_lastFrameQpc.QuadPart,now.QuadPart,boundary);
    const double scale=1000./g_qpcFreq.QuadPart;
    if (!boundary && dtMs>=100 && g_cfg.enable_spike_catcher && g_fastJoinInProgress.load()) {
        const char* stage=g_fastJoinLuaInitTick.load() ? "Lua+world" :
                          g_fastJoinWorkshopDoneTick.load() ? "map" : "connect+Workshop";
        TurboLog("[JoinGap] Present %.2fms ending in %s | cumulative scripts=%.2fms materials=%ums",
                 dtMs,stage,g_joinScriptUs.load()/1000.,g_fastJoinSessionMatSkips.load());
    }
    if (span.first) {
        worldFrame=0;
        if (g_cfg.enable_spike_catcher)
            TurboLog("[Spawn] boundary gap=%.2fms loading=%.2fms firstWorld=%.2fms",
                     dtMs,span.loading*scale,span.play*scale);
        g_samples.ms.clear();
        g_worstFrameMs=0;
        g_lastReportQpc.QuadPart=now.QuadPart-span.play;
        g_prevFrames=frames-1;
        g_prevDrawCalls=g_stats.draw_calls.load();
        g_prevStateTotal=g_stats.state_calls_total.load();
        g_prevStateFiltered=g_stats.state_calls_filtered.load();
        g_prevConstTotal=g_stats.const_calls_total.load();
        g_prevConstFiltered=g_stats.const_calls_filtered.load();
        dtMs=span.play*scale;
    }
    if (boundary && now.QuadPart>=boundary) {
        ++worldFrame;
        const auto age=(now.QuadPart-boundary)*scale;
        if (g_cfg.enable_spike_catcher && age-dtMs<6000 && dtMs>=g_cfg.spike_threshold_ms)
            TurboLog("[Spawn] Present #%llu start=+%.2fms duration=%.2fms",
                     (unsigned long long)worldFrame,age-dtMs,dtMs);
    }
    g_lastFrameQpc = now;
    if (g_cfg.log_stats && dtMs > 0) {
        g_worstFrameMs = std::max(g_worstFrameMs, dtMs);
        g_samples.ms.push_back(dtMs);
    }

    if (!g_bannerPrinted && frames == 30 && g_cfg.print_console_banner) {
        g_bannerPrinted = true;
        RefreshThreadPoolCount();
        uint64_t nowMs = GetTickCount64();
        double bootSec = (g_bootAttachTickMs > 0 && nowMs >= g_bootAttachTickMs)
                         ? double(nowMs - g_bootAttachTickMs) / 1000.0 : 0.0;
        double dxvkSec = (g_bootAttachTickMs > 0 && g_bootCreateDevTickMs >= g_bootAttachTickMs)
                         ? double(g_bootCreateDevTickMs - g_bootAttachTickMs) / 1000.0 : 0.0;
        g_stats.fastboot_total_sec.store(bootSec, std::memory_order_relaxed);
        TurboConsoleMsg(
            "[GModTurbo v6.1] Active | FastBoot v%d: %.2fs (DXVK %.2fs | Skipped %u local addons | Prewarm %lluMB/%.0fms) | Preset=%s | %s | CPU=%uP/%uE Pool=%u | F11=Menu | Alt+F11=Profiler",
            g_cfg.fastboot_v4 && g_cfg.enable_fast_boot ? 4 : 3, bootSec, dxvkSec,
            g_stats.fastboot_addons_skipped.load(std::memory_order_relaxed),
            (unsigned long long)g_stats.prewarmed_mb.load(std::memory_order_relaxed),
            g_stats.prewarm_ms.load(std::memory_order_relaxed),
            TurboPresetName(g_cfg.preset),
            g_stats.dxvk_active.load() ? "DXVK 3.2 Vulkan" : "Native DX9",
            g_topo.pCorePhysicalCount, g_topo.eCoreCount,
            g_stats.threadpool_threads.load());
    }

    if (!g_cfg.log_stats) return;
    double elapsed = (double)(now.QuadPart - g_lastReportQpc.QuadPart) / (double)g_qpcFreq.QuadPart;
    if (elapsed >= (double)std::max(g_cfg.stats_interval_sec, 2)) {
        uint64_t dFrames   = frames - g_prevFrames;
        uint64_t curDraws  = g_stats.draw_calls.load(std::memory_order_relaxed);
        uint64_t curStTot  = g_stats.state_calls_total.load(std::memory_order_relaxed);
        uint64_t curStFilt = g_stats.state_calls_filtered.load(std::memory_order_relaxed);
        uint64_t curCTot   = g_stats.const_calls_total.load(std::memory_order_relaxed);
        uint64_t curCFilt  = g_stats.const_calls_filtered.load(std::memory_order_relaxed);

        uint64_t dDraws  = curDraws  - g_prevDrawCalls;
        uint64_t dStTot  = curStTot  - g_prevStateTotal;
        uint64_t dStFilt = curStFilt - g_prevStateFiltered;
        uint64_t dCTot   = curCTot   - g_prevConstTotal;
        uint64_t dCFilt  = curCFilt  - g_prevConstFiltered;

        double fps = dFrames / elapsed;
        double avgMs = (dFrames > 0) ? (elapsed * 1000.0 / dFrames) : 0.0;
        double drawsPerFrame = (dFrames > 0) ? ((double)dDraws / dFrames) : 0.0;
        double stPct = (dStTot > 0) ? (100.0 * (double)dStFilt / (double)dStTot) : 0.0;
        double cPct  = (dCTot  > 0) ? (100.0 * (double)dCFilt  / (double)dCTot)  : 0.0;

        // Compute true 1% Low FPS from worst 1% frametimes
        double low1Fps = g_samples.summarize(fps);
        frame::report(g_samples, double(g_qpcFreq.QuadPart), g_mainThreadId, renderThreadId);

        g_stats.last_avg_fps.store(fps, std::memory_order_relaxed);
        g_stats.last_low1_fps.store(low1Fps, std::memory_order_relaxed);
        g_stats.last_avg_draws.store(drawsPerFrame, std::memory_order_relaxed);

        TurboLog("STATS | FPS: %.1f (1%% Low: %.1f, avg %.2fms, peak %.2fms) | Draws/f: %.0f | State: %.1f%% | Const: %.1f%% | Bones: %llu | HiZ: %llu(SENT:%llu) | SP: %llu | Small: %llu | Part: %llu | Interp: %llu | Anim: %llu | Think: %llu | FS: %llu | VGUI: %llu/%llu/%llu | Shadows: %llu | Slab: %llu | Pool: %u",
                 fps, low1Fps, avgMs, g_worstFrameMs, drawsPerFrame, stPct, cPct,
                 (unsigned long long)g_stats.bones_cached_hits.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.hiz_culled_models.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.sent_hiz_culled.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.staticprops_culled.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.small_models_culled.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.particles_culled.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.interp_throttled.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.anim_throttled.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.think_throttled.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.fs_neg_cache_hits.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.surface_text_hits.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.surface_rgba_skipped.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.surface_draw_skipped.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.shadows_throttled.load(std::memory_order_relaxed),
                 (unsigned long long)g_stats.slab_alloc_hits.load(std::memory_order_relaxed),
                 g_stats.threadpool_threads.load(std::memory_order_relaxed));

        g_prevFrames        = frames;
        g_prevDrawCalls     = curDraws;
        g_prevStateTotal    = curStTot;
        g_prevStateFiltered = curStFilt;
        g_prevConstTotal    = curCTot;
        g_prevConstFiltered = curCFilt;
        g_worstFrameMs      = 0.0;
        g_samples.ms.clear();
        if (frame::compare) frame::benchmark.advance(g_hud.in_world.load(std::memory_order_relaxed));
        g_lastReportQpc     = now;
    }
}

void EnginePatch_Shutdown() {
    g_running.store(false, std::memory_order_release);
    FileSystemTurbo_Shutdown();
    SurfaceTurbo_Shutdown();
    ServerBrowserTurbo_Shutdown();
    FastDLTurbo_Shutdown();
    WorkshopTurbo_Shutdown();
    if (g_watcherThread) {
        WaitForSingleObject(g_watcherThread, 500);
        CloseHandle(g_watcherThread);
        g_watcherThread = nullptr;
    }
    if (g_cfg.timer_resolution_05ms) {
        timeEndPeriod(1);
    }
    TurboLog("GModTurbo v6.1 shutdown complete.");
}
