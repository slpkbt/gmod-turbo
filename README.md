# GModTurbo x64

[![Release](https://img.shields.io/github/v/release/slpkbt/gmod-turbo)](https://github.com/slpkbt/gmod-turbo/releases/latest)
[![CI](https://img.shields.io/github/actions/workflow/status/slpkbt/gmod-turbo/ci.yml?label=build)](https://github.com/slpkbt/gmod-turbo/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

Drop-in native C++20 `d3d9.dll` proxy and runtime optimizer for **Garry's Mod (64-bit `win64` public & `x86-64` beta)** on Windows, bundled with **DXVK 3.2** (with automatic fallback to native Windows D3D9 when Vulkan 1.3 is unavailable).

GModTurbo does not patch any game binaries on disk. It intercepts hot paths inside `client.dll`, `lua_shared.dll`, `vguimatsurface.dll`, `filesystem_stdio.dll`, `tier0.dll`, `vstdlib.dll`, `engine.dll`, and `shaderapidx9.dll` at runtime to reduce single-threaded Source 1 CPU bottlenecks, eliminate disk/GC frametime spikes, and speed up game startup, server joins, and disconnects.

---

## Install

Requires **Windows 10/11 (64-bit)** and 64-bit Garry's Mod — works out of the box on both the **public default `win64` build** (`buildid 27128702`+) and the **`x86-64` beta branch**.

### PowerShell one-liner

```powershell
irm https://raw.githubusercontent.com/slpkbt/gmod-turbo/main/scripts/web_install.ps1 | iex
```

The installer pulls the latest GitHub release, verifies `SHA256`, detects your Steam `GarrysMod` library via `libraryfolders.vdf`, checks Vulkan support, backs up any existing `d3d9.dll`, and writes `d3d9.dll`, `d3d9_dxvk.dll`, `dxvk.conf`, `gmod_turbo.ini`, and `gmodturbo_probe.exe` into `GarrysMod\bin\win64\`.

### Manual install / uninstall

1. Download `GModTurbo-x64.zip` from [Releases](https://github.com/slpkbt/gmod-turbo/releases/latest), extract it, and run:
   ```powershell
   powershell -ExecutionPolicy Bypass -File install.ps1
   ```
   Optional flags: `-Preset Quality|Balanced|MaxFPS|Extreme` (default `Quality`), `-AddDefenderExclusion` (run as Admin to exclude `garrysmod\cache\lua` and `cache\workshop` from Windows Defender).
2. To uninstall, run `uninstall.ps1` or delete `d3d9.dll`, `d3d9_dxvk.dll`, `dxvk.conf`, `gmod_turbo.ini`, and `gmodturbo_probe.exe` from `GarrysMod\bin\win64\`.

---

## Live DarkRP Benchmarks

All numbers below were captured on a live populated DarkRP server (`rp_bangclaw_umb_v1a`) rather than an empty sandbox map.

**Test system and server profile:**
- **Hardware:** Intel Core i5-13600KF (6P+8E / 20T), NVIDIA RTX 5060, Windows 11 x64
- **Display / Preset:** `2560x1440` Borderless Fullscreen, `Preset=Quality` (**0% visual quality reduction**: full shadows, 3D skybox, reflections, facials, and decals enabled)
- **Server load:** `rp_bangclaw_umb_v1a`, 17 mounted Workshop GMAs (`1,593 MB`), `1,790` client Lua files, custom Srlion `hook` module, custom 2D HUD (`umb.hud`), cosmetics/hats, and custom scripted entities (trees, garlands, winter filters)
- **Measurement:** Built-in `Alt+F11` 100 Hz RIP + `RtlVirtualUnwind` wait-stack + Lua hook profiler and rolling 10-second `gmod_turbo.log` frametime windows

![GModTurbo v6.0 Live DarkRP Benchmarks](assets/benchmark.png)

### Framerate and frametime (live DarkRP, `Preset=Quality`)

| Scenario (`rp_bangclaw_umb_v1a`) | Before v6.0 | GModTurbo v6.0 | Delta |
| :--- | :---: | :---: | :---: |
| City gameplay (`610-770` draw calls/f), Avg FPS | `105-140 FPS` | **`198-221 FPS`** (`4.54-4.96 ms`) | **+75%** |
| City gameplay (`610-770` draw calls/f), 1% Low | `25-45 FPS` | **`60-74 FPS`** | **+94%** |
| Dense city hub (`1,376-1,412` draw calls/f), Avg FPS | `92.2 FPS` | **`122.5 FPS`** | **+33%** |
| Dense city hub (`1,376-1,412` draw calls/f), 1% Low | `26.3 FPS` (`81.3 ms` peak) | **`47.1 FPS`** (`31.5 ms` peak) | **+79% 1% Low / -61% peak** |
| Mid-game streaming hitches (district flyover) | `173-754 ms` | **`16-38 ms`** | Eliminated via `1.59 GB` `bgIO=1` prewarm |
| Sandbox reference (`gm_construct`, `Quality` / `Extreme`) | `~310 FPS` (stock) | **`471.2 FPS`** / **`966.8 FPS`** | `1% Low 444.6 FPS` on `Extreme` |

### Main-thread profiler breakdown (`Alt+F11`, 10s @ 100 Hz)

| Measured hotspot | Before v6.0 | GModTurbo v6.0 | Cause / fix |
| :--- | :---: | :---: | :--- |
| `client.dll` Main Thread share | `42.7%` | **`27.1%`** | Hi-Z + `UpdateClientSideAnimation` + `ClientThink` + SSE2 bone reuse |
| `ents.FindByClass` (`client.dll+0xCBBF0`) | `11.0%` | **`0.0%`** | Hooked `FindAndRunScript` (`vt[97]`) to cache before addons localize upvalues |
| `vguimatsurface` `GetTextSize` C++ calls | `5,170,000 / 10s` (`6.7%`) | **`~2,900 / 10s`** | LuaJIT L1 cache + `16384x128` C++ `SurfaceTurbo` cache (`1,769x` fewer calls) |
| `ThreadedBoneSetup` wait (`ZwWaitForAlertByThreadId`) | `5.9%` | **`0.0%`** | Dedicated `vstdlib` Pool=8 at `ABOVE_NORMAL` off Core 0/1 |
| `HUDPaint:umb.hud` *(optional 60 Hz HUD RT ON)* | `64.57 ms/s` | **`12.81 ms/s`** | Opt-in offscreen RT 2D HUD compositor (`5.0x` reduction) |

### Boot, join, and disconnect timings

| Stage | Stock GMod x64 | GModTurbo v6.0 | Notes |
| :--- | :---: | :---: | :--- |
| EXE launch to live Main Menu | `~6.8s` warm / `10-12s` cold | **`1.20s`** | `FastBoot v3` + `MenuBoot v2` + `180 MB` Wave-1 prewarm |
| Workshop mount (`17` server GMAs) | `4.5s+` Steam WebAPI wait | **`73-108 ms`** | Local UGC 2.0 `GMAD` mount (first join and rejoins) |
| Full DarkRP join (`1,790` Lua files, `17` GMAs) | `46s+` | **`21.3-23.4s`** | `4 MB/s` `CNetChan` + 8-thread speculative LZMA unpack |
| Legacy Workshop LZMA extract (`500 MB`) | `14.2s` (1 thread) | **`2.4s`** | 12-thread native C 7-Zip LZMA decoder |
| Server disconnect (heavy DarkRP) | `10-30s` freeze | **Instant async** | Non-blocking `ILuaThreadedCall::Cancel()` offload |

<details>
<summary>Raw 8-minute DarkRP session counters and sandbox <code>net_graph</code> screenshot</summary>

From a single 8-minute session on `rp_bangclaw_umb_v1a` (`Preset=Quality`, `gmod_turbo.log`):
- `MemTurbo v2` slab allocations (`16B-8KB`): `73,650,357`
- `UpdateClientSideAnimation` skipped (offscreen / behind walls): `12,346,125`
- `VGUI GetTextSize` cache hits: `11,365,200`
- `Interpolate()` offscreen/behind-wall skips: `3,644,184`
- `ClientThink` (`CLIENT_THINK_ALWAYS`) skips: `1,534,793`
- `SetupBones()` cached / SSE2-translated reuses: `826,257`
- `StaticProp` / BSP Hi-Z occluded models culled: `604,180` / `140,107` (`23,358` SENTs & players)
- Post-spawn background GMA prewarm (`bgIO=1`): `1,593 MB` across `17` GMAs in `4.3s`

Sandbox peak `net_graph` capture:

![Sandbox net_graph capture](assets/fps_2194.png)

</details>

---

## Architecture & What Changed in v6.0 – v6.3

![GModTurbo v6.0 Hook Architecture and CPU Scheduler](assets/architecture.png)

### What's New in v6.3 (Public `win64` + `ServerBrowserTurbo v6.3`)
- **Full Public `win64` (`buildid 27128702`) + `x86-64` Beta Compatibility:** Dynamically adapts hooks and struct offsets at runtime so a single `d3d9.dll` supports both branches seamlessly:
  - `tier0.dll` (`CommandLine_Tier0` fallback + `ICommandLine` vtable slot detection) & `VEngineCvar004` field/setter support for `FastBoot` and `ConVar` enforcement
  - `VMaterialSystem080` (`vt[66]/vt[67]` vs `vt[70]/vt[71]`) prologue auto-detection for `UncacheUnusedMaterials` / `CacheUsedMaterials`
  - `VGUI_Surface030` `-4` vtable shift + dynamic `m_DrawTextColor.a` offset extraction (`0x33` vs `0x2b`)
  - `VFileSystem022` (`vt0` `-4` shift & `OpenEx` slot `69` detection via `IBaseFileSystem::Open` call displacement)
  - `shaderapidx9.dll` shader transition dedup signature + `GameUI.dll` `CConsolePanel` `voff=0x210`/`0x280` fallback
  - `CServerAddons` dynamic workshop mount vtable slot decoding, `GModDataPack::vt[0]` `[rbp-0x21]` LZMA extract call-site, and wildcarded `LuaCacheTurbo` register match
- **`ServerBrowserTurbo v6.3` & Mega-Search:** Paced UDP A2S query pool (`SIO_UDP_CONNRESET` storm fix), memoized Chromium JS list/gamemode batcher (`StripWeirdSymbols` / `DoWeHaveMap` O(1) updates), optional external `gmodturbo_probe.exe` VPN split-tunnel interface auto-probe (`2W @ <=400 pps`), accurate 8-digit A2S `netVersion` extraction (`versionStr` instead of `ver:` tag, eliminating false "Outdated" badges and `+300` rank penalties), and tuned `CNetChan` Lua file download pacing to eliminate mid-transfer stalls.

### What's New in v6.1
- **Auto `fps_max` Uncap (`FpsMax=-1`):** Garry's Mod `x86-64` registers `fps_max` with a hardcoded default of `150` and does not archive it to `config.cfg`, causing every launch to burn ~10% of the main thread inside `CEngine::Frame` `ThreadSleep` / `Plat_FloatTime`. In auto mode (`-1`), GModTurbo lifts the stock `150` cap to `0` (unlimited) while leaving any user-configured cap intact.
- **Anti-Atomic LuaJIT GC Drain (`GCPause=165`, `GCBudgetUs=450`):** Live `SpikeCatcher` telemetry identified LuaJIT `lj_gc_step` / `propagatemark` (`lua_shared.dll+0x1F2D0`/`0x20D60`) as 68% of all 25-180 ms DarkRP hitches. Upgraded `FrameBudgetGC` to drain up to `16x16 KB` per normal frame (`<=0.45 ms` strict QPC cap) plus `2x8 KB` (`<=0.15 ms`) on heavy combat frames so GC debt does not accumulate into stop-the-world pauses inside `lua_newuserdata`/`lua_pushstring`.
- **Spike Catcher (`EnableSpikeCatcher=1`, `SpikeThresholdMs=25`):** Hitch-triggered 1 kHz main-thread stack sampler on background cores (zero suspends during normal frames; uses cached PE `.pdata` tables + `RtlVirtualUnwind` without taking loader locks) paired with a Lua slow-hook ring buffer. Logs the exact native call chain and slow Lua events of every frame `>=25 ms` to `gmod_turbo.log`.
- **3D Skybox Lua Render-Pass Skip (`SkipSkyboxLuaPass=1`):** Skips `Pre/PostDraw{Opaque,Translucent}Renderables` Lua hooks during the 3D skybox pass (`bDrawingSkybox == true`), where most DarkRP 3D2D addons draw twice per frame unnecessarily (630K+ redundant passes skipped per session).
- **Pre-Load Parallel GMA Prewarm + Adaptive `FastBoot v4` + F4 Model Prewarm:** Starts warming mounted server GMAs (up to 2 GB / 25% free RAM) across 4 background threads immediately after local UGC 2.0 mount so disk I/O overlaps with map/network loading instead of waiting until after spawn; runs boot prefetch across up to 6 threads (`engine.dll`, `materialsystem.dll`, `shaderapidx9.dll`, `hl2_textures_dir.vpk`, `hl2_sound_misc_dir.vpk`, `game_sounds_manifest.txt`); prewarms `settings/spawnlist` and DarkRP `RPExtraTeams`/entity/shipment models (`EnableModelPrewarm=1`, `<=2 ms`/idle frame).

### 1. Parallel AVX2/SSE2 Hi-Z Occlusion & Visibility Feedback (`render_turbo.cpp`)
- **Min-Z Mip Pyramid (`256x144` + `64x36` 4x4 mip):** Rasterizes up to `4,096` `worldspawn`/`func_detail` triangles per frame (`160x92` / `1,536` triangles on `<=3`-core CPUs) using runtime-dispatched AVX2 (`__attribute__((target("avx2,fma")))`) with a portable SSE2 fallback. Zero global `-mavx2` compiler flags are used, so the DLL runs on any x86-64 CPU.
- **Zero-overhead adaptive worker dispatch:** Uses a Dekker `seq_cst` worker wakeup guard so small scenes stay L2-hot on the calling thread and parallel workers only wake on heavy frames (`>=1,400` screen triangles or `>=1,024` static props).
- **Extended RTTI coverage:** Extends BSP Hi-Z culling (`voff=8, vt[10]`, bounds-guarded, no small-prop culling in `Quality`) to `C_SENT_anim`, `C_SENT_AI`, `C_LuaNextBot`, and `C_GMOD_Player`, alongside `StaticPropMgrClient004::DrawStaticProps` (`vt[13]`) and `CNewParticleEffect::DrawModel` (`voff=16, vt[10]`).
- **4-subsystem visibility feedback (`g_visTrack[2048]`):** Entities occluded behind BSP walls automatically throttle `SetupBones` (`vt[16]`), `UpdateClientSideAnimation` (`vt[236]` across 108+ vtables), `Interpolate` (`vt[100]`), and `ClientThink` (`voff=24, vt[1]`, with a `CLIENT_THINK_ALWAYS` pass detector and `(0,0,0)` global-controller safety guard) to 1/6-1/8 rate, resetting immediately on the first visible frame.
- **2,048-slot BoneCache + SSE2 translation:** Translates cached bone matrices up to `64u` of linear movement (`CopyAndTranslateBones`) for distant, offscreen, or occluded players instead of rebuilding full skeletal hierarchies.

### 2. Pre-Addon Lua & VGUI Accelerators (`engine_patch.cpp`, `surface_turbo.cpp`)
- **Pre-addon installation (`CLuaInterface::FindAndRunScript`, `vt[97]`):** Installs Lua accelerators ~36 ms into `Starting Lua` before gamemode or addon scripts execute, so addons caching `local FindByClass = ents.FindByClass` bind to the cached wrapper.
- **Event-driven entity caches:** Multi-frame caches invalidated on `OnEntityCreated`, `EntityRemoved`, `ClientsideModel`, `CreateClientProp`, and `CreateClientside` (plus a 12-20 frame safety TTL) for `ents.GetAll`, `player.GetAll`, `ents.FindByClass`, `ents.FindByModel`, and `ents.FindByName`; 1-frame caches for `ents.FindInSphere` and `ents.FindInBox`; weak-key `Entity:GetClass()`; zero-C++ `LocalPlayer()`.
- **Two-level text measurement & static material cache:** LuaJIT L1 `surface.GetTextSize` cache (invalidated on `OnScreenSizeChanged` and case-insensitive `surface.CreateFont`) backed by an expanded `16384x128` C++ `SurfaceTurbo` cache (`VGUI_Surface030` `vt[79]`/`vt[80]`), plus a static `Material()` cache that skips dynamic `!` targets, `data/` paths, and error materials.
- **Optional 60 Hz 2D HUD RT Compositor (`EnableHudRtCache`):** Disabled by default (`0`), live-toggleable in `F11`. Renders `HUDPaint` into an offscreen RGBA render target at 60 Hz and blits it every frame (automatically running at full framerate while the cursor is visible, with `pcall`-safe RT/blend restoration). Useful on DarkRP servers whose 2D HUD takes 50+ ms/s.
- **Post-spawn CVar enforcer:** Re-applies the active visual preset at `PostBoot`, `OnFirstWorldFrame`, and `+2.5s` after spawn so server `InitPostEntity` scripts cannot silently disable `r_3dsky`, reflections, detail props, or shadows while `Preset=Quality` is selected.

### 3. Universal CPU Scheduler, MMCSS & `MemTurbo v2` (`engine_patch.cpp`, `mem_turbo.cpp`)
- **3-tier adaptive topology:** Detects hybrid Intel P+E CPUs, homogeneous AMD Ryzen / Intel CPUs, and low-core laptops (`<=3` cores) automatically via `GetLogicalProcessorInformationEx` + `EfficiencyClass`:
  - **Tier A (`>=6` fast/physical cores):** Core 0 exclusive to Main Thread, Core 1 exclusive to Render Thread, Cores `2..N-1` for `vstdlib` Pool=8 (`ABOVE_NORMAL`) + Hi-Z workers, E-cores or overflow cores for CEF, DXVK shader compilers, and background prewarm.
  - **Tier B (`4-5` cores):** Core 0 isolated for Main Thread (hard-pinned when `>=8` logical threads), Cores `1..N-1` shared by Render + `vstdlib` workers + 2 Hi-Z workers.
  - **Tier C (`<=3` cores):** No hard affinity masks (OS scheduler stays free), ideal-core hints only, single-threaded `160x92` Hi-Z, `Pool=4..6`.
- **Windows MMCSS + Anti-EcoQoS:** Dynamically loads `avrt.dll` to register Main (`AVRT_PRIORITY_CRITICAL`) and Render (`AVRT_PRIORITY_HIGH`) under the `"Games"` MMCSS profile, disables Windows 11 EcoQoS throttling (`PROCESS_POWER_THROTTLING_EXECUTION_SPEED`), and throttles `GetAsyncKeyState(VK_F11)` polling.
- **`MemTurbo v2` (`tier0.dll` `g_pMemAlloc`):** Expanded to `512 MB` lazy virtual reserve with 10 branchless size classes (`16B` to `8192B`), covering `6,144B` `Matrix3x4[128]` bone arrays, `KeyValues`, `CUtlMemory`, and VGUI allocations on lock-free thread-local slabs.

### 4. FastBoot, Hyper-Join, Zero-Stutter I/O & FastDisconnect (`workshop_turbo.cpp`, `filesystem_turbo.cpp`, `fastdl_turbo.cpp`)
- **FastBoot v4** uses the latency of local font reads to select up to six prefetch workers. It warms UI files and records up to 512 distinct successful asset paths before Menu Lua in `bin/win64/gmod_turbo_boot_v4.txt`. The next launch groups nearby reads in base VPKs. A 32 MiB budget covers extra font, loose file and archive reads. The engine still opens and validates its own files. A thread-local cache reuses positive asset existence checks for up to 32 ms within one search path generation.
- In `[FastBoot]`, set `FastBootV4=0` to restore the legacy plan or `EnablePageCachePrewarm=0` to disable prefetch and learning. Restart the game after changing these settings. Missing history falls back to the built-in plan. `BootProfiler=1` records the main thread until Menu Lua. Compare the GameUI interval in `boot_profile.tsv` separately from the banner timer, which runs from DLL attachment to the 30th frame.
- **Boot & Borderless Fullscreen:** Auto-injects safe startup flags (`-novid -nohltv -nopreload* -nojoy -nosteamcontroller -nocrashdialog -noipx -windowed -noborder`), skips startup local Workshop enumeration (`ISteamUGC` `vt[74..75]`), prewarms engine binaries on boot, and defers non-critical `mainmenu.lua` loads (`MenuBoot v2`).
- **Hyper-Join:** Uncaps `CNetChan` (`rate 4194304`, `net_splitpacket_maxrate 2097152`, `net_splitrate 8`), mounts local UGC 2.0 `GMAD` addons directly without waiting 4.5s for Steam WebAPI, decompresses arriving UDP Lua payloads speculatively across 8 threads (`GModDataPack::vt[0]` + `LZMA::Extract`), offloads `cache/lua/` writes across 6 threads, accelerates `sv_downloadurl` FastDL with 8 WinHTTP keep-alive connections, and skips redundant `ForceAllTexturesIntoHardware` stalls.
- **Post-spawn background GMA prewarm (`bgIO=1`):** Warms mounted server GMAs (`download/models`, `materials`, `sound`, `spawnicons`) into the OS page cache using `THREAD_MODE_BACKGROUND_BEGIN` (`IoPriorityVeryLow`) with an adaptive RAM cap (up to `2,048 MB`, never exceeding 25% of available RAM), preventing 150-750 ms disk stalls when moving between map districts.
- **Zero-stutter misc:** SQLite `WAL` + `64 MB mmap` (`cl.db`/`mn.db`/`sv.db`), `SpawnIcon:SetModel` frame-budget queue (`12` sync + `16`/frame), `VFileSystem022` 16,384-slot seqlock negative lookup cache, `CConsolePanel::ColorPrint` spam deduplication, async `ILuaThreadedCall::Cancel()` `FastDisconnect`, and `Host_Shutdown`-gated `FastQuit`.

---

## Controls & Presets

| Hotkey | Action |
| :--- | :--- |
| `F11` | Toggle in-game configuration menu (auto-saves to `gmod_turbo.ini`) and print session telemetry to console |
| `Alt + F11` | Run 10-second profiler (100 Hz Main/Render RIP + `WAIT-CALLERS` + Lua `TOP-8` hooks -> console & `gmod_turbo.log`) |
| `Shift + F11` | Hot-reload `gmod_turbo.ini` without restarting |
| `Ctrl + F11` | Toggle the native Loading HUD card |

### Visual presets (switchable live via `F11`)

| Preset | Visual changes | Description |
| :--- | :--- | :--- |
| `Quality` *(default)* | None | Stock shadows, 3D skybox, water reflections, facials, and decals; all CPU, Vulkan, Hi-Z, Lua, VFS, and I/O optimizations active |
| `Balanced` | Minimal | Disables RTT player shadows (`r_shadowrendertotexture 0`) and model decals, caps dynamic lights (`r_maxdlights 16`); preserves 3D skybox, water, and facials |
| `MaxFPS` | Moderate | Disables RTT shadows, decals, facial flexes/eyes/teeth, water reflections, muzzle light; `r_maxdlights 4`, `10px` prop cull, `1600u` particle cull |
| `Extreme` | Aggressive | Disables dynamic lights (`r_dynamic 0`), 3D skybox, detail props, ragdoll collisions, `r_lod 2`, `18px` prop cull, `1100u` particle cull |

---

## Known Limitations

- **Source 1 single-thread ceiling:** `client.dll` and LuaJIT 2.1 execute on a single main thread. Once native engine overhead is removed, heavy server-side Lua addons (`PostDrawTranslucentRenderables`, `HUDPaint`, `Think`) define the remaining FPS cap. On an i5-13600KF + RTX 5060 in DarkRP, the render thread and GPU remain ~75-85% idle even at 200 FPS.
- **Missing / unsafe Source 1 multicore CVars:** `r_threaded_renderables`, `cl_threaded_client_leaf_system`, and `r_threaded_client_shadow_manager` do not exist in Garry's Mod 64-bit binaries (neither public `win64` nor `x86-64` beta). `r_queued_decals` exists, but is intentionally forced to `0` (`v6.0.1`) because Source 1's `R_DrawDecalsAllImmediate_Queued` worker races with main-thread decal eviction (`NULL` `decal->material` crash at `engine.dll+0x1361A0`).
- **Task Manager CPU %:** A 20-thread CPU running a saturated single-threaded game thread reports ~15-25% total utilization in Task Manager. Use `Alt+F11` to inspect actual Main Thread bottlenecks rather than aggregate CPU percentage.
- **60 Hz HUD RT (`EnableHudRtCache`):** Off by default because some custom DarkRP HUDs mix 3D `cam.Start3D` calls or non-standard stencil ops inside `HUDPaint`. Toggle it live in `F11` to test on your server.

---

## Building from Source

Requires only [Zig](https://ziglang.org/) (`winget install zig.zig`) on Windows — no Visual Studio or MSVC toolchain needed:

```powershell
git clone https://github.com/slpkbt/gmod-turbo.git
cd gmod-turbo
powershell -ExecutionPolicy Bypass -File build.ps1
```

`build.ps1` downloads official DXVK 3.2, compiles the 7-Zip LZMA C decoder and standalone x64 C++20 `d3d9.dll` (zero external MinGW/GCC runtime dependencies), and packages `dist\GModTurbo-x64.zip`. CI verifies every push and release tag with a PE export/import audit.

---

## License

- GModTurbo: [MIT License](LICENSE)
- [DXVK](https://github.com/doitsujin/dxvk): zlib/libpng
- [7-Zip LZMA SDK](https://github.com/ip7z/7zip): Public Domain
