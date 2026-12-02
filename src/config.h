#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <string>

struct TurboConfig {
    // Rendering backend
    bool use_dxvk = true;
    bool enable_state_cache = true;

    // CPU & Threading
    bool enable_threadpool_unlock = true;
    int  threadpool_max_threads = 0; // 0 = auto (all P-cores / min(logical-2, 12))
    bool enable_hybrid_affinity = true;
    bool demote_chromium_subprocesses = true;
    bool high_process_priority = true;
    bool timer_resolution_05ms = true;

    // LuaJIT 2.1 native VM tuning
    bool enable_luajit_turbo = true;
    int  luajit_maxmcode_kb = 16384; // default GMod is 512 KB
    int  luajit_maxtrace = 8000;     // default GMod is 1000
    int  luajit_gc_pause = 160;
    int  luajit_gc_stepmul = 300;

    // Engine ConVar multithreading + DarkRP pipeline enforcer
    bool enable_cvar_enforcer = true;
    bool aggressive_darkrp_visuals = true;
    bool disable_3dsky = false;

    // Multi-threaded Workshop Downloader & LZMA Pre-Extractor
    bool enable_workshop_turbo = true;
    int  workshop_extract_threads = 0; // 0 = auto (up to 12 threads)

    // Network & Lua file download throughput (CNetChan)
    bool enable_network_turbo = true;

    // Telemetry
    bool log_stats = true;
    bool print_console_banner = true;
    int  stats_interval_sec = 10;
};

struct TurboStats {
    std::atomic<uint64_t> frames{0};
    std::atomic<uint64_t> draw_calls{0};
    std::atomic<uint64_t> state_calls_total{0};
    std::atomic<uint64_t> state_calls_filtered{0};
    std::atomic<uint64_t> state_cache_invalidations{0};
    std::atomic<uint64_t> luajit_states_patched{0};
    std::atomic<uint32_t> threadpool_threads{0};
    std::atomic<uint64_t> workshop_queued{0};
    std::atomic<uint64_t> workshop_extracted{0};
    std::atomic<bool>     dxvk_active{false};
};

extern TurboConfig g_cfg;
extern TurboStats  g_stats;
extern wchar_t     g_moduleDir[MAX_PATH];

void TurboLogInit();
void TurboLog(const char* fmt, ...);
void TurboConsoleMsg(const char* fmt, ...);
void TurboLoadConfig();
void EnginePatch_Init();
void EnginePatch_OnPresent(DWORD renderThreadId);
void EnginePatch_Shutdown();

// Workshop Turbo module
void WorkshopTurbo_TryHook();
void WorkshopTurbo_Shutdown();
