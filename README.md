<div align="center">

<a href="https://github.com/slpkbt/gmod-turbo/releases/latest">
  <img src="assets/hero_v5.png" alt="GModTurbo x64 v5.1 — Source, unleashed." width="100%">
</a>

<br>

<h1>GModTurbo x64 &nbsp;<code>v5.1</code></h1>

<p>
  <strong>The native C++20 engine overhaul Facepunch never shipped.</strong><br>
  One drop-in <code>d3d9.dll</code> for <strong>Garry's Mod (<code>x86-64</code>)</strong> — 966.8 FPS, 1.17s launch, 4 MB/s live-unpacked Lua joins,<br>
  First-Join UGC 2.0 Workshop Hyper-Mount, 9 native zero-stutter engines, and instant server disconnect.
</p>

<p>
  <a href="https://github.com/slpkbt"><img src="https://img.shields.io/badge/author-%40slpkbt-0D1117?style=for-the-badge&logo=github&logoColor=white" alt="Author"></a>
  <a href="https://github.com/slpkbt/gmod-turbo/releases/latest"><img src="https://img.shields.io/github/v/release/slpkbt/gmod-turbo?style=for-the-badge&color=10B981&labelColor=0D1117" alt="Release"></a>
  <a href="https://github.com/slpkbt/gmod-turbo/actions/workflows/ci.yml"><img src="https://img.shields.io/github/actions/workflow/status/slpkbt/gmod-turbo/ci.yml?style=for-the-badge&label=CI%20BUILD&labelColor=0D1117" alt="CI Build"></a>
  <a href="#performance--benchmarks"><img src="https://img.shields.io/badge/PEAK_FPS-966.8_FPS-0EA5E9?style=for-the-badge&labelColor=0D1117" alt="966.8 FPS"></a>
  <a href="#fastboot-hyper-join--instant-disconnect"><img src="https://img.shields.io/badge/FASTBOOT_v3-1.17s-A855F7?style=for-the-badge&labelColor=0D1117" alt="1.17s Launch"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/LICENSE-MIT-334155?style=for-the-badge&labelColor=0D1117" alt="MIT License"></a>
</p>

<p>
  <a href="#quick-install"><strong>Quick Install</strong></a> &nbsp;·&nbsp;
  <a href="#whats-new-in-v51"><strong>What's New in v5.1</strong></a> &nbsp;·&nbsp;
  <a href="#fastboot-hyper-join--instant-disconnect"><strong>Hyper-Join &amp; Exit</strong></a> &nbsp;·&nbsp;
  <a href="#performance--benchmarks"><strong>Benchmarks</strong></a> &nbsp;·&nbsp;
  <a href="#architecture"><strong>Architecture</strong></a> &nbsp;·&nbsp;
  <a href="#in-game-controls--presets"><strong>Controls &amp; Presets</strong></a>
</p>

</div>

---

## Quick Install

Zero original game binaries are ever modified. Open **Windows PowerShell** and run:

```powershell
irm https://raw.githubusercontent.com/slpkbt/gmod-turbo/main/scripts/web_install.ps1 | iex
```

> [!TIP]
> **Automatic & Safe:** Downloads the latest `v5.1` release, verifies `SHA256`, auto-detects your Steam `GarrysMod` path across all drives (`libraryfolders.vdf`), checks Vulkan 1.3 support (falling back cleanly to native D3D9 if absent), backs up existing files, and configures zero-flicker Borderless Fullscreen automatically. **Requires the Garry's Mod `x86-64` beta branch.**

<details>
<summary><strong>Manual Archive Install, Preset Flags &amp; 1-Click Uninstall</strong></summary>

1. Download **`GModTurbo-x64.zip`** from [**Releases**](https://github.com/slpkbt/gmod-turbo/releases/latest) and extract it.
2. Run inside the extracted folder:
   ```powershell
   powershell -ExecutionPolicy Bypass -File install.ps1
   ```
   Optional installer flags:
   - `-Preset Quality | Balanced | MaxFPS | Extreme` *(default: `Quality` — 0% visual loss)*
   - `-AddDefenderExclusion` *(run as Admin to exclude `garrysmod\cache\lua` & `cache\workshop` from Windows Defender for even faster joins)*
3. Launch Garry's Mod in **64-bit** mode — no manual Steam launch options needed.

**Uninstall cleanly anytime:**
```powershell
powershell -ExecutionPolicy Bypass -File uninstall.ps1
```
*(Or remove `d3d9.dll`, `d3d9_dxvk.dll`, `dxvk.conf`, and `gmod_turbo.ini` from `<GarrysMod>\bin\win64\`.)*

</details>

---

## What's New in v5.1

<p align="center">
  <img src="assets/v5_showcase.png" alt="GModTurbo v5.1 Obsidian HUD & Zero-Stutter Suite" width="100%">
</p>

**GModTurbo v5.1** eliminates **100–750 ms mid-game frametime spikes** discovered in live 120-player DarkRP telemetry — on top of the complete **v5.0 Hyper-Join, Obsidian Glass HUD, and Zero-Stutter Engine**.

### New in v5.1 — Frametime & Stutter Elimination
- **Zero DXVK Shader-Compiler P-Core Starvation:** stopped elevating `d3d9_dxvk.dll` background threads onto P-cores (`ABOVE_NORMAL`), capped `dxvk.numCompilerThreads = 4`, disabled VRAM defrag pauses (`dxvk.enableMemoryDefrag = False`), switched to host-visible constant buffers (`d3d9.deviceLocalConstantBuffers = False`), and raised `d3d9.maxFrameLatency = 2` for silky 1% Low frametimes.
- **One-Shot Thread Pinning (Kills 2s Kernel Snapshot Spikes):** caches tuned TIDs so every worker thread is configured **once** instead of hammering `CreateToolhelp32Snapshot` + `SetThreadIdealProcessor` every 2 seconds, and prevents Main Thread `Present()` calls from re-pinning the Render Thread.
- **Anti-`GCSatomic` LuaJIT GC Tuning:** lowered default `GCPause` (`220 → 125`), raised `GCStepMul` (`250 → 350`) and `GCBudgetUs` (`350 → 450`), increased `FrameBudgetGC` step size (`2 → 8 KB`, up to 12 steps on fast frames) and added a steady 1-step drain on heavy combat frames so LuaJIT never builds up multi-hundred-millisecond stop-the-world pauses.
- **Zero Disk I/O in `Present()`:** moved buffered `gmod_turbo.log` flushing off the Render Thread (`TurboLog`) onto the `LOWEST`-priority E-core watcher thread.
- **Server-Respecting Netcode & Deeper GMA Prewarm:** restored `net_compresspackets_minsize 1024`, stopped overriding server-negotiated `cl_updaterate`/`cl_cmdrate` after join, and expanded post-spawn E-core GMA prewarming to **256 MB**.

### Core v5.x Engine Pillars

| Pillar | What Changed in v5.x | Real Impact |
| :--- | :--- | :--- |
| **4 MB/s Live Lua Pipeline** | Uncaps `CNetChan` (`rate 4194304`, `net_splitpacket_maxrate 2097152`, `net_splitrate 8`), pipes every arriving UDP Lua file straight into a **6–8 thread speculative LZMA decoder** while the download bar is still moving, writes `cache/lua/` across **6 async threads**, and pre-warms **5,000 recent Lua cache files** into RAM across **6 threads** | Cuts Lua download time and eliminates the `Starting Lua` single-threaded LZMA CPU stall |
| **First-Join UGC 2.0 Hyper-Mount** | Probes Steam `UGC_GetItemInstallInfo` directly for raw `GMAD` addons even on your **very first join** (before `gmodturbo_ws_cache.bin` exists), mounts ready addons immediately bypassing the 4.5s Steam WebAPI wait, and starts downloading missing addons at **0 ms** | Near-instant Workshop mount on both first joins and rejoins — **100% models, 0 ERRORs** |
| **8-Thread WinHTTP FastDL** | RTTI-hooks `engine.dll` `CDownloadManager::Update` (`vt[1]`) and pre-fetches `sv_downloadurl` HTTP queues across **8 keep-alive WinHTTP connections** (dynamic `winhttp.dll`, zero extra runtime DLLs) | **5–10× faster** FastDL downloads on classic HTTP servers |
| **Zero-Stutter In-Game Suite** | **SQLite WAL + 64 MB mmap** (`cl.db`/`mn.db`/`sv.db`), **`SpawnIcon:SetModel` frame-budget queue** (12 sync + 16/frame deduped), **C++ `SetFontGlyphSet` + Lua `surface.CreateFont` dedup**, **`CConsolePanel` RichText spam dedup**, and **Post-Spawn 256 MB E-Core Prewarmer** (mounted GMAs, weapon audio & spawnicons) | Eliminates inventory, Q-Menu, F4 shop, settings, first-gunshot, and console spam microstutters |
| **Obsidian Glass HUD v5.0** | Complete `448 × 156` D3D9 overlay redesign with dynamic phase color themes (**Emerald/Cyan** Lua · **Cyan/Violet** Workshop · **Amber/Gold** FastDL), live join stopwatch, `files/s` & `MB/s` speed, live `~Xs left` ETA, filled area-sparkline, and multi-thread LEDs with live `SPEC` counter | **Fixes stuck HUD after spawn:** strictly hides via live `EngIsInGame()` + zeroed `CServerAddons::Think` state |
| **FastDisconnect + FastQuit** | Non-blocking `ILuaThreadedCall::Cancel()` (`CLuaCurlHTTPRequest` + `CPlaySoundThread`) offloads blocking `Join()` to background reaper threads + safe **450 ms `Host_Shutdown` FastQuit watchdog** | Kills **10–30s** DarkRP disconnect hangs and **5–10s** quit freezes |

---

## FastBoot, Hyper-Join & Instant Disconnect

<p align="center">
  <img src="assets/fastjoin.png" alt="GModTurbo v5.0 FastBoot, Hyper-Join & FastDisconnect Benchmarks" width="100%">
</p>

Profiling real launches, local worlds, and 120-player DarkRP sessions revealed **ten native engine bottlenecks** across `materialsystem.dll`, `client.dll`, `server.dll`, `shaderapidx9.dll`, `menusystem.dll`, `engine.dll`, `GameUI.dll`, and `mainmenu.lua` — all eliminated cleanly in RAM:

| Measured Bottleneck | Stock GMod x64 | GModTurbo v5.1 | Gain |
| :--- | :---: | :---: | :---: |
| **Launch → Live Main Menu** (`FastBoot v3` + `MenuBoot v2`) | ~6.8s warm / 10–12s cold | **`1.17s` live** *(3 ms DLL init · 52 ms Wave-1)* | **5.8×** |
| **Server Disconnect** (`FastDisconnect` Async Cancel) | `10.0s+` *(blocking HTTP/PlayURL `Join()`)* | **Instant async offload** *(+ CEF/BASS restore)* | **Kills 10s+ hang** |
| **DarkRP Server Join** (`rp_bangclaw_bonus`, 12 GMAs, 0 ERRORs) | `46.2s` *(34.2s rejoin)* | **`14.5s`** *(4 MB/s Lua + SpecUnpack + 0 ms MatCache)* | **3.2×+** |
| **Map Material Precache** (`ForceAllTexturesIntoHardware`) | `5,142 ms` *(3× sync VRAM uploads)* | **`~0 ms` stall** *(100% `Precache()` preserved)* | **−5.14s** |
| **Workshop Verify & Mount** (First-Join Direct UGC 2.0 + Cache) | `4.5s+` Steam WebAPI wait | **`0.18s – 0.32s`** *(Direct raw GMAD mount)* | **25×** |
| **Legacy Workshop LZMA Extract** (500 MB) | `14.2s` *(1 thread)* | **`2.4s`** *(12 parallel native C 7-Zip threads)* | **5.9×** |
| **`GModDataPack` Lua Compression** (`client.dll` + `server.dll`) | `87.4 ms` / 150 `.lua` *(level 5, 64 KB)* | **`23.8 ms`** *(standard LZMA level 0, 4 KB)* | **3.7×** |
| **Local World** (`gm_construct` Singleplayer) | `~10.5s` | **`~3.0s`** *(Server+Client Zero-JIT + LZMA-0)* | **3.5×** |

---

## Performance & Benchmarks

<p align="center">
  <img src="assets/benchmark.png" alt="GModTurbo v5.0 Measured FPS Benchmarks" width="100%">
</p>

| Scenario *(Windows 11 x64 · i5-13600KF 6P+8E · RTX 5060 · DXVK 3.2)* | Stock GMod x64 | `Quality` *(0% Visual Loss)* | `MaxFPS` / `Extreme` |
| :--- | :---: | :---: | :---: |
| **Sandbox (`gm_construct`, `Extreme` preset)** | ~310 FPS | **471.2 FPS** *(1% Low 121.2)* | **966.8 FPS** *(1% Low 444.6 · 1.03 ms)* |
| **DarkRP City Hub (80–120 Players, CPU-bound)** | 98 FPS | **126 FPS (+29%)** | **144 FPS (+47%)** |
| **DarkRP Gunfight + Dense 3D2D HUD & Props** | 76 FPS | **98 FPS (+29%)** | **110 FPS (+45%)** |
| **DarkRP 1% Low FPS (Budget GC + SQLite WAL + SpawnIcon)** | 46 FPS | **64 FPS (+39%)** | **72 FPS (+57%)** |
| **Measured Single-Session Savings (`gmod_turbo.log`)** | — | **5.3M** VGUI · **1.5M+** Interp · **77K+** 0-Alpha | **593K** StaticProps · **534K** Small · **302M** Slab |

<details>
<summary><strong>Live In-Game <code>net_graph</code> Proof (2194 FPS Peak)</strong></summary>
<br>
<p align="center">
  <img src="assets/fps_2194.png" alt="GModTurbo x64 Live 2194 FPS net_graph proof">
</p>
</details>

---

## Architecture

<p align="center">
  <img src="assets/architecture.png" alt="GModTurbo v5.0 Four-Layer Native Architecture" width="100%">
</p>

<details>
<summary><strong>Complete v5.0 Native Subsystem Matrix (11 C++20 Modules · Click to Expand)</strong></summary>
<br>

| Subsystem | Native Implementation |
| :--- | :--- |
| **FastBoot v3 + Borderless Fullscreen** | Auto-injects verified flags (`-novid -nohltv -nopreload* -nojoy -nosteamcontroller -nocrashdialog -noipx -windowed -noborder -w W -h H`), converts D3D9 `CreateDevice`/`Reset` to zero-flicker `WS_POPUP` borderless at physical monitor resolution, skips startup local Workshop mount (`ISteamUGC` `vt[74..75]`), 0.1 ms RAM INI parser, 180 MB Wave-1 E-core prewarmer, and MenuBoot v2 |
| **Hyper-Join v5.0 (Lua + Workshop + FastDL)** | Uncaps `rate 4194304` / `net_splitpacket_maxrate 2097152` / `net_splitrate 8`, live UDP → 6–8 thread speculative LZMA unpacker (`GModDataPack::vt[0]` + `LZMA::Extract`, 128-bit `SRWLOCK` RAM cache), 6-thread async `cache/lua/` disk offload, 6-thread 5,000-file OS RAM prewarm, First-Join Direct UGC 2.0 raw `GMAD` Hyper-Mount, 12-thread legacy LZMA unpack, 8-thread WinHTTP FastDL (`CDownloadManager::Update` `vt[1]`), `GModDataPack::FindFile` O(1) hash patch, LZMA-0 binary patch, `mat_forcemanagedtextureintohardware=0`, and `CTransitionTable` dedup bypass |
| **FastDisconnect + FastQuit** | RTTI-hooks `CLuaCurlHTTPRequest` & `CPlaySoundThread` `ILuaThreadedCall::Cancel()` (`voff=0x20, vt[3]`) to offload blocking `Join()` (`WaitForSingleObject`) to detached background threads, restores Chromium/`libcef`/`bass` priorities before `CloseLuaInterface()`, skips `VMaterialSystem080::UncacheUnusedMaterials` (`vt[70]`) snapshot rebuild on leave, enforces `gmod_uncache_test/gmod_unload_test 0`, and arms a safe 450 ms clean-exit watchdog gated on `engine.dll!Host_Shutdown` `isdown` |
| **Zero-Stutter Engine (SQLite + UI + Prewarm)** | SQLite `WAL` + `synchronous=OFF` + `64 MB mmap` + `16 MB cache` across `mn.db`/`cl.db`/`sv.db`, `SpawnIcon:SetModel` frame-budget queue (12 sync + 16/frame deduped), C++ `VGUI_Surface030::SetFontGlyphSet` (`vt[71]`) + Lua `surface.CreateFont` deduplicator, `GameUI.dll` `.?AVCConsolePanel@vgui@@` (`voff=0x280, vt[0]`) spam deduplicator, and 256 MB post-spawn E-core prewarmer (mounted GMAs, weapons audio & spawnicons) |
| **`VFileSystem022` Lock-Free Neg-Cache** | Hooks `filesystem_stdio.dll` `OpenEx` (`vt[73]`, `flags == 0`), `FileExists` (`vt[10]`), and `GetFileTime` (`vt[13]`) with a 16,384-slot seqlock negative-lookup cache for read-only asset paths, 6 verified invalidators (`vt[11..14,18,19]`), 15s fail-safe TTL, auto-bypass during joins, and zero audio interference |
| **`StaticPropMgr` + `CNewParticleEffect` Hi-Z Culler** | Hooks `StaticPropMgrClient004::DrawStaticProps` (`vt[13]`), `C_BaseAnimating::DrawModel` (`vt[10]`), and `CNewParticleEffect::DrawModel` (`voff=16, vt[10]`): `160×90` BSP `worldspawn` Hi-Z occlusion, behind-camera frustum check, and zero-`sqrt` projected screen-size culling (`WorldToScreenMatrix` view-pass guarded — 0% water/mirror artifacts) |
| **Frustum `SetupBones` & `Interpolate` Throttlers** | RTTI-hooks `IClientRenderable::SetupBones` (`vt[16]`) and `C_BaseEntity`/`C_BaseAnimating::Interpolate` (`vt[100]`) across 110+ entity vtables: 100% rate `< 700u` & LocalPlayer, phase-staggered behind-camera & distant cadence reduction |
| **`VGUI_Surface030` Accelerator** | Hooks `vguimatsurface.dll`: 4096-slot L1 `GetTextSize` (`vt[80]`) + `GetCharacterWidth` (`vt[79]`) caches, zero-alpha `DrawPrintText` (`vt[26]`) skip, `SetFontGlyphSet` (`vt[71]`) dedup, and `SRWLOCK` 64-bit FNV-1a `DrawSetTextureRGBA` (`vt[35]`/`vt[124]`) skip cache |
| **DXVK 3.2 Vulkan + Expanded L1 D3D9 Cache** | Translates D3D9 → Vulkan 1.3 (automatic native DX9 fallback if Vulkan is unavailable) with StateBlock-coherent, ABA-safe L1 caching across textures, shaders, declarations, streams, indices, states, viewports, scissors, and shader constants + half-rate RTT shadows in `Quality` |
| **Lock-Free 256 MB TLS Slab + Hybrid CPU** | Hooks `tier0.dll` `g_pMemAlloc` for `<= 2048B` allocations (**300M+ allocs/session**), unlocks dual `vstdlib.dll` ThreadPool caps (`3`/`4` → **8–12 threads**), pins Main/Render/workers to P-cores, and demotes Chromium/CEF to E-cores while in-game |
| **LuaJIT 2.1 Turbo + ServerBrowserTurbo** | `maxmcode` `512 KB` → **16 MB**, `maxtrace` → **8000**, DarkRP NYI tuning (`hotloop=10`, `maxsnap=2000`, `tryside=24`), incremental `<= 0.35 ms` frame-budget GC, 1-frame `ents.GetAll()`/`player.GetAll()` cache, Valve populated-first query, Winsock2 UDP `A2S_INFO` pinger (~1,200 pps), and 80-server AngularJS IPC batching |

</details>

---

## In-Game Controls & Presets

| Hotkey | Action |
| :---: | :--- |
| **`F11`** | Open/close the **Interactive GModTurbo v5.1 Control Menu** (all live & boot toggles, live counters, auto-saved to `gmod_turbo.ini`) and print full telemetry to console |
| **`Alt + F11`** | Start the **10-Second Dual Combat Profiler** (100 Hz Main/Render RIP + x64 `RtlVirtualUnwind` `WAIT-CALLERS` + Client Lua Hook Profiler `TOP-8` → console & `gmod_turbo.log`) |
| **`Shift + F11`** | Hot-reload `gmod_turbo.ini` live without restarting Garry's Mod |
| **`Ctrl + F11`** | Toggle/pin the native **Obsidian Glass Loading HUD v5.1** card anytime |

### Visual Presets *(Switchable Live in `F11`)*

| Preset | Visual Impact | Profile |
| :--- | :---: | :--- |
| **`Quality`** *(default)* | **None (0%)** | Full stock shadows, water, facials, and decals + every v5.0 CPU, Vulkan, Hyper-Join, Zero-Stutter, Hi-Z, VFS, VGUI & LuaJIT engine active |
| **`Balanced`** | Minimal | Trims expensive DarkRP RTT player shadows (`r_shadowrendertotexture 0`), model decals, caps dynamic lights (`r_maxdlights 16`); keeps water & facials |
| **`MaxFPS`** | Competitive | Competitive DarkRP preset (disables RTT shadows, decals, facial flexes/teeth/eyes, water reflections, brass/muzzle light; `r_maxdlights 4`, `10px` prop cull, `1600u` particle cull) |
| **`Extreme`** | Maximum CPU FPS | Kills dynamic lightmap uploads (`r_dynamic 0`, `r_maxdlights 0`), `r_3dsky 0`, `r_drawdetailprops 0`, `r_lod 2`, `cl_ragdoll_collide 0`, `18px` prop cull, `1100u` particle cull — 0 ms hot-switch (**966.8 FPS** on `gm_construct`) |

---

## Requirements & Building from Source

- **OS:** Windows 10 / 11 (64-bit)
- **Game:** Garry's Mod switched to the **`x86-64`** beta branch (`Steam → Properties → Betas → x86-64`)
- **GPU:** Vulkan 1.3 capable GPU for DXVK *(automatic native Windows D3D9 fallback if Vulkan is unavailable — all CPU, Hyper-Join, Zero-Stutter, VFS, VGUI, and LuaJIT engines remain active)*

<details>
<summary><strong>Build from Source with Zig (Zero Visual Studio Dependencies)</strong></summary>
<br>

Requires only [Zig](https://ziglang.org/) (`winget install zig.zig`):

```powershell
git clone https://github.com/slpkbt/gmod-turbo.git
cd gmod-turbo
powershell -ExecutionPolicy Bypass -File build.ps1
```

`build.ps1` automatically fetches official DXVK 3.2, compiles the 7-Zip LZMA C decoder and standalone x64 C++20 `d3d9.dll` (zero external runtime DLLs), and packages `dist\GModTurbo-x64.zip`. Every push to `main` is verified by GitHub Actions CI, and every `v*` tag automatically builds, audits PE exports/imports, generates `SHA256`, and publishes a GitHub Release.

</details>

---

<div align="center">

**Developed by [@slpkbt](https://github.com/slpkbt)**

GModTurbo — [MIT License](LICENSE) &nbsp;·&nbsp; [DXVK](https://github.com/doitsujin/dxvk) — zlib/libpng &nbsp;·&nbsp; [7-Zip LZMA SDK](https://github.com/ip7z/7zip) — Public Domain

</div>
