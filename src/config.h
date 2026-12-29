#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <string>

enum class TurboPreset : int {
    Quality  = 0, // Zero visual quality loss (default)
    Balanced = 1, // Slight shadow/decal trim, keeps water & facials
    MaxFPS   = 2, // Competitive DarkRP maximum FPS
    Custom   = 4,
    Extreme  = 3  // Absurd FPS: r_dynamic 0, aggressive LOD, 18px small-prop culler, 1/12 behind-cam bones
};

struct TurboConfig {
    // Profile preset
    TurboPreset preset = TurboPreset::Quality;

    bool ui_russian = false;
    bool ui_sounds = true;
    int ui_volume = 25;
    bool pipeline_static_props = true;
    int parallel_projection = 1;
    bool frame_profile = false;

    // Rendering backend
    bool use_dxvk = true;
    bool enable_borderless_fullscreen = true; // v4.1: Native-res borderless windowed (zero black-screen mode switch & instant Alt-Tab)
    bool enable_state_cache = true;
    bool queued_materials = true;
    bool trim_material_uploads = true;
    bool enable_shader_const_cache = true;
    bool enable_resource_cache = true; // v3.2: SetTexture/VS/PS/Decl/Stream/Indices/ConstB cache

    // v3.2/v3.6 Deep Engine Optimizations
    bool enable_slab_allocator = true;  // tier0.dll g_pMemAlloc lock-free thread-local slab
    bool enable_bone_cache = true;      // Adaptive + Behind-Camera Frustum C_BaseAnimating::SetupBones cache
    bool enable_smart_shadows = true;   // Half-rate RTT shadow cache in Quality preset
    bool enable_hiz_occlusion = true;   // Conservative BSP worldspawn software Hi-Z occlusion culler
    bool enable_staticprop_cull = true; // v3.6: StaticPropMgr Hi-Z + Screen-Size Projected Culler
    bool enable_surface_turbo = true;   // v3.6/v4.1: VGUI_Surface030 GetTextSize/CharWidth L1 + DrawSetTextureRGBA + zero-alpha DrawPrintText
    bool enable_filesystem_cache = true;// v4.1: VFileSystem022 lock-free negative-lookup cache (kills mid-combat ZwReadFile stalls)
    bool enable_particle_cull = true;   // v4.1: CNewParticleEffect behind-camera, distance & BSP Hi-Z culler
    bool enable_interp_throttle = true; // v4.1: Behind-camera & far C_BaseEntity/C_BaseAnimating::Interpolate throttle
    bool enable_lua_ent_cache = true;   // v4.1: Client 1-frame snapshot cache for ents.GetAll() / player.GetAll() + Lua Hook Profiler

    // CPU & Threading
    bool native_prop_commands = true;
    bool parallel_scene = true;
    bool pin_visibility_workers = false; // restart only
    bool enable_threadpool_unlock = true;
    int  threadpool_max_threads = 0; // 0 = auto (all P-cores / min(logical-2, 12))
    bool enable_hybrid_affinity = true;
    bool demote_chromium_subprocesses = true;
    bool high_process_priority = true;
    bool timer_resolution_05ms = true;

    // LuaJIT 2.1 native VM tuning
    bool enable_luajit_turbo = true;
    bool enable_frame_budget_gc = true;
    int  luajit_maxmcode_kb = 16384; // default GMod is 512 KB
    int  luajit_maxtrace = 8000;     // default GMod is 1000
    int  luajit_gc_pause = 165;
    int  luajit_gc_stepmul = 220;
    int  luajit_gc_budget_us = 450;  // max 0.45ms per normal frame (prevents 25-180ms atomic GC spikes)

    // Engine ConVar multithreading + preset visual rules
    bool enable_cvar_enforcer = true;
    bool disable_3dsky = false;

    // Multi-threaded Workshop Downloader & LZMA Pre-Extractor
    bool enable_workshop_turbo = true;
    int  workshop_extract_threads = 0; // 0 = auto (up to 12 threads)
    bool show_loading_hud = true;      // Native D3D9 overlay above GMod's Workshop loading bar
    int  net_speed_mbps = 0;           // 0 = auto ISP tier scale, or exact Mbps (e.g. 100/300/500/1000)

    // Network & Lua file download throughput (CNetChan + Async Lua Cache)
    bool enable_network_turbo = true;
    bool enable_async_lua_cache = true;
    int  net_rate = 1048576;
    int  net_splitpacket_maxrate = 524288;
    int  net_splitrate = 3;
    int  net_maxroutable = 1180;

    // v6.2 Multi-Threaded Server Browser Turbo (All Categories + Parallel UDP A2S_INFO + Menu JS Batcher)
    bool enable_server_browser_turbo = true;
    bool server_browser_game_route_only = true;
    bool server_browser_populated_first = true;
    bool server_browser_prewarm = false;
    int  server_browser_threads = 0; // 0 = auto (8..16 parallel UDP sockets/workers)

    // FastBoot (EXE -> Main Menu acceleration)
    bool enable_fast_boot = true;
    bool enable_async_asset_load = true;
    bool enable_skip_startup_workshop = false; // v4.2 FastBoot v3: skip mounting local subscribed Workshop GMAs at boot (server Workshop 100% intact!)

    // v3.4/v3.5-EXP FastJoin (Connect -> Spawn acceleration & deferred post-spawn streaming)
    bool remember_join_files = true;
    bool enable_fast_join = true;         // GC deferral during Starting Lua, cache/lua prewarm, loading.lua O(N^2) fix, async sound/level cache
    bool enable_fast_disconnect = true;   // v4.3 FastDisconnect: instant leave-server (un-throttle CEF/BASS, JIT/GC off before lua_close, skip UncacheUnusedMaterials snapshot recompute, force gmod_uncache_test/gmod_unload_test 0)
    bool enable_fast_quit = false;         // v4.4 FastQuit: 0.6s clean exit watchdog after Host_WriteConfiguration (kills 5-10s quit hang)
    bool enable_parallel_lua_unpack = true; // v4.4 Parallel Speculative LZMA unpack for GModDataPack Starting Lua (6-8 threads)
    bool enable_sqlite_wal = true;        // v4.4 SQLite WAL + 64MB mmap for cl.db/mn.db/sv.db (kills inventory/addon sql.Query microstutters)
    bool enable_fastdl_parallel = true;   // v4.4 8-thread WinHTTP keep-alive FastDL pre-downloader (sv_downloadurl)
    bool modernConsole = true;
    bool enable_console_dedup = false;     // v4.4 GameUI CConsolePanel spam deduplicator (kills RichText console stutters)
    bool enable_postspawn_prewarm = true; // v4.4 Post-spawn E-core prewarmer for mounted GMAs, weapons audio & spawnicons
    bool enable_spawnicon_throttle = true;// v4.4 Frame-budget SpawnIcon:SetModel queue (kills 1-3s Q-menu/Inventory/F4 open freeze)
    bool enable_font_dedup = true;        // v4.4 C++ SetFontGlyphSet + Lua surface.CreateFont deduplicator
    bool enable_hud_rt_cache = false;     // v6.0 Optional 60Hz Offscreen RT 2D HUD Compositor (live F11 toggle!)
    bool fastboot_v4 = true;
    bool boot_profiler = false;
    bool enable_spike_catcher = false;     // v6.1 Hitch-triggered main-thread stack sampler (logs native + Lua culprit of every frame >= SpikeThresholdMs)
    int  spike_threshold_ms = 25;         // v6.1 Spike Catcher frame-time threshold
    bool skip_skybox_lua_pass = true;     // v6.1 Skip Pre/PostDraw{Opaque,Translucent}Renderables Lua hooks during the 3D skybox pass
    bool enable_model_prewarm = true;     // v6.1 Post-spawn idle util.PrecacheModel of DarkRP jobs/F4 entities/shipments (kills first F4/scoreboard open hitch)
    int  fps_max = -1;                    // v6.1 -1=auto (lift GMod x64 stock fps_max 150 -> 0), 0=unlimited, N=cap, <-1 = never touch
    int  fastjoin_mode = 1;               // 0=Normal (v3.4), 1=Hyper (Burst Workshop + Zero-JIT StartingLua + Uncapped loading, 0 ERRORs)
    bool skip_remote_loadingurl = false;   // cl_enable_loadingurl 0 (skip heavy 10-40MB server YouTube/WebM loading screens)
    bool skip_fastdl_sounds = false;      // cl_downloadfilter nosounds (optional; default keeps cl_downloadfilter all so 0 ERRORs)

    // Telemetry & hotkeys
    bool log_stats = true;
    bool print_console_banner = true;
    bool enable_hotkeys = true; // F11 = live stats, Shift+F11 = hot-reload ini
    int  stats_interval_sec = 10;
};

struct TurboStats {
    std::atomic<uint64_t> frames{0};
    std::atomic<uint64_t> draw_calls{0};
    std::atomic<uint64_t> state_calls_total{0};
    std::atomic<uint64_t> state_calls_filtered{0};
    std::atomic<uint64_t> const_calls_total{0};
    std::atomic<uint64_t> const_calls_filtered{0};
    std::atomic<uint64_t> res_calls_total{0};
    std::atomic<uint64_t> res_calls_filtered{0};
    std::atomic<uint64_t> state_cache_invalidations{0};
    std::atomic<uint64_t> bones_cached_hits{0};
    std::atomic<uint64_t> bones_total_calls{0};
    std::atomic<uint64_t> shadows_throttled{0};
    std::atomic<uint64_t> hiz_culled_models{0};
    std::atomic<uint64_t> hiz_occluder_tris{0};
    std::atomic<uint64_t> staticprops_culled{0};
    std::atomic<uint64_t> small_models_culled{0};
    std::atomic<uint64_t> surface_text_hits{0};
    std::atomic<uint64_t> surface_rgba_skipped{0};
    std::atomic<uint64_t> surface_draw_skipped{0};
    std::atomic<uint64_t> fs_neg_cache_hits{0};
    std::atomic<uint64_t> particles_culled{0};
    std::atomic<uint64_t> interp_throttled{0};
    std::atomic<uint64_t> anim_throttled{0};
    std::atomic<uint64_t> think_throttled{0};
    std::atomic<uint64_t> sent_hiz_culled{0};
    std::atomic<uint64_t> slab_alloc_hits{0};
    std::atomic<uint64_t> luajit_states_patched{0};
    std::atomic<uint64_t> luajit_gc_steps{0};
    std::atomic<uint32_t> threadpool_threads{0};
    std::atomic<uint64_t> workshop_queued{0};
    std::atomic<uint64_t> workshop_extracted{0};
    std::atomic<uint64_t> lua_files_cached_async{0};
    std::atomic<uint64_t> servers_fast_loaded{0};
    std::atomic<uint64_t> servers_cached_count{0};
    std::atomic<uint32_t> server_browser_workers{0};
    std::atomic<double>   server_browser_last_ms{0.0};
    std::atomic<uint64_t> fastjoin_lua_prewarmed{0};
    std::atomic<uint64_t> fastjoin_matcache_skipped{0};
    std::atomic<uint64_t> fastjoin_workshop_bursts{0};
    std::atomic<double>   fastjoin_last_sec{0.0};
    std::atomic<double>   fastdisconnect_last_ms{0.0};
    std::atomic<uint64_t> fastdisconnect_async_cancels{0};
    std::atomic<uint64_t> lua_spec_unpacked{0};
    std::atomic<uint64_t> fastdl_prefetched{0};
    std::atomic<uint64_t> console_spam_filtered{0};
    std::atomic<uint64_t> fonts_deduped{0};
    std::atomic<uint64_t> spawnicons_throttled{0};
    std::atomic<uint64_t> postspawn_prewarmed_mb{0};
    std::atomic<uint64_t> prewarmed_mb{0};
    std::atomic<double>   prewarm_ms{0.0};
    std::atomic<uint32_t> fastboot_addons_skipped{0};
    std::atomic<double>   fastboot_total_sec{0.0};
    std::atomic<double>   last_avg_fps{0.0};
    std::atomic<double>   last_low1_fps{0.0};
    std::atomic<double>   last_avg_draws{0.0};
    std::atomic<bool>     dxvk_active{false};
};

struct WorkshopHudState {
    std::atomic<uint64_t> last_active_tick{0};
    std::atomic<uint32_t> queue_remaining{0};
    std::atomic<uint32_t> session_total{0};
    std::atomic<uint32_t> dl_active{0};
    std::atomic<uint32_t> dl_pending{0};
    std::atomic<uint32_t> dl_ready{0};
    std::atomic<uint32_t> extract_workers_total{0};
    std::atomic<uint32_t> extract_workers_mask{0};
    std::atomic<uint32_t> extract_queue_size{0};
    std::atomic<uint32_t> session_extracted{0};
    std::atomic<uint64_t> extract_bytes_out{0};
    // Lua file download + Async Lua Cache Writer telemetry
    std::atomic<uint64_t> lua_last_tick{0};
    std::atomic<uint32_t> lua_done{0};
    std::atomic<uint32_t> lua_total{0};
    std::atomic<uint32_t> lua_cache_workers_total{0};
    std::atomic<uint32_t> lua_cache_workers_mask{0};
    std::atomic<uint32_t> lua_cache_queue_size{0};
    std::atomic<uint32_t> lua_cache_written{0};
    std::atomic<uint32_t> lua_spec_ready{0};
    std::atomic<uint64_t> lua_bytes_written{0};
    std::atomic<uint64_t> connect_start_tick{0};
    std::atomic<bool>     in_world{false};
    std::atomic<bool>     pinned_visible{false};
};

#if defined(TURBO_RUNTIME)
// Refresh a whole snapshot only after a successful publication. The reader
// owns its local copy. Writers never touch storage used by a render worker.
extern std::atomic<uint64_t> g_configEpoch;
void TurboRefreshSnapshot(TurboConfig& local, uint64_t& epoch);
inline const TurboConfig& TurboSnapshot() {
    static thread_local constinit TurboConfig local{};
    static thread_local constinit uint64_t epoch = 0;
    if (epoch != g_configEpoch.load(std::memory_order_acquire))
        TurboRefreshSnapshot(local, epoch);
    return local;
}
#define g_cfg (TurboSnapshot())
#else
extern TurboConfig g_cfg;
#endif
extern TurboStats       g_stats;
extern WorkshopHudState g_hud;
extern wchar_t          g_moduleDir[MAX_PATH];
extern uint64_t         g_bootAttachTickMs;
extern uint64_t         g_bootCreateDevTickMs;

const char* TurboPresetName(TurboPreset p);
const char* FastJoinModeName(int mode);
void TurboLogInit();
void TurboLog(const char* fmt, ...);
void TurboLogFlush();
void TurboConsoleMsg(const char* fmt, ...);
void TurboLoadConfig();
bool TurboReloadConfig();
void TurboSaveConfig();
bool TurboApplyConfig(const TurboConfig& next);
bool TurboImportConfig();
bool TurboExportConfig();
bool TurboResetConfig();
bool TurboRestartPending();
bool TurboSelectPreset(TurboPreset);
bool TurboMenu_Input(HWND, UINT, WPARAM, LPARAM);
void FastBoot_InjectCommandLine();
void FastBoot_StartPrewarmAsync();
void MenuBootTurbo_OnPreCycle(void* pMenuLuaState);
void FastJoin_OnConnectStart(const char* address=nullptr);
void FastJoin_TouchLuaActivity();
void FastJoin_OnWorkshopDone();
void FastJoin_OnFirstWorldFrame();
bool FastJoin_IsInProgress();
bool EnginePatch_ClientActive();
void EnginePatch_Init();
void EnginePatch_OnPresent(DWORD renderThreadId);
void EnginePatch_OnHotReloadMainThread();
void EnginePatch_RequestApplyCVars();
void EnginePatch_PrintLiveStatus();
void EnginePatch_StartCombatProfiler();
void EnginePatch_Shutdown();
DWORD_PTR EnginePatch_GetHiZWorkerMask();
DWORD_PTR EnginePatch_GetBgMask();
uint32_t  EnginePatch_GetHiZWorkerCount();
bool      EnginePatch_HasAVX2();

// Workshop Turbo module
void WorkshopTurbo_TryHook();
void WorkshopTurbo_OnDisconnect();
void WorkshopTurbo_StartPreLoadPrewarm();
void WorkshopTurbo_StartLocalPrewarm(uint64_t server, bool remember);
void WorkshopTurbo_StopPrewarm();
void WorkshopTurbo_Shutdown();

// Parallel FastDL Pre-Downloader module (v4.4)
void FastDLTurbo_TryHook();
void FastDLTurbo_Shutdown();

// VGUI Surface Turbo module (v3.6/v4.1)
void SurfaceTurbo_TryHook();
void SurfaceTurbo_OnReset();
void SurfaceTurbo_Shutdown();

// VFileSystem022 Negative-Lookup Cache module (v4.1)
void FileSystemTurbo_TryHook();
void FileSystemTurbo_Invalidate();
void FileSystemTurbo_Shutdown();

// Native D3D9 Loading & Network Telemetry HUD Overlay
void LoadingHud_Render(void* pD3DDevice9);
void LoadingHud_OnReset();
void LoadingHud_Shutdown();

// v3.2 Interactive F11 Control Menu Overlay
void TurboMenu_Toggle();
bool TurboMenu_IsOpen();
void TurboMenu_Render(void* pD3DDevice9, HWND hWnd);
void TurboMenu_OnReset();
void TurboMenu_Shutdown();

// v3.2 Lock-Free Slab Allocator (tier0.dll g_pMemAlloc)
void MemTurbo_Init();
void MemTurbo_Shutdown();

// v3.2 Render Engine Optimizer (SetupBones Cache + Smart RTT Shadows + BSP Hi-Z Occlusion)
void RenderTurbo_TryHook();
void RenderTurbo_OnPresent();
void RenderTurbo_Shutdown();

// v3.3 Server Browser Turbo (Steam priority hook + Async Winsock2 UDP A2S_INFO + Menu Lua/JS Batcher)
void ServerBrowserTurbo_TryHook();
void ServerBrowserTurbo_OnMenuCycle(void* pMenuLuaState);
void ServerBrowserTurbo_Shutdown();
