![GModTurbo x64 v4.2 — Source, rebuilt.](assets/hero_v4.png)

# GModTurbo x64 v4.2

[![Author](https://img.shields.io/badge/author-%40slpkbt-111114?style=flat-square&logo=github)](https://github.com/slpkbt)
[![Release](https://img.shields.io/github/v/release/slpkbt/gmod-turbo?style=flat-square&color=0A84FF)](https://github.com/slpkbt/gmod-turbo/releases/latest)
[![CI](https://img.shields.io/github/actions/workflow/status/slpkbt/gmod-turbo/ci.yml?style=flat-square&label=CI%20build)](https://github.com/slpkbt/gmod-turbo/actions/workflows/ci.yml)
[![Platform](https://img.shields.io/badge/platform-Windows%20x86--64-0A84FF?style=flat-square)](#requirements)
[![Peak FPS](https://img.shields.io/badge/Extreme%20FPS-966.8%20FPS-30D158?style=flat-square)](#performance--benchmarks)
[![FastBoot](https://img.shields.io/badge/FastBoot%20v3-1.17s%20Launch-BF5AF2?style=flat-square)](#fastboot-v3--fastjoin-v3--what-facepunch-never-fixed)
[![License](https://img.shields.io/badge/license-MIT-30D158?style=flat-square)](LICENSE)

**The native C++20 engine overhaul Facepunch never shipped.**

Developed by **[@slpkbt](https://github.com/slpkbt)** for **Garry's Mod (`x86-64` branch)** — one drop-in `d3d9.dll` that eliminates a decade of Source Engine bottlenecks directly in memory: **966.8 FPS (444.6 FPS 1% Low)** on `gm_construct` (`Extreme`), **+29–47% FPS** on 80–120 player DarkRP, **1.17s to live Main Menu** (`FastBoot v3` + zero-flicker Borderless Fullscreen), and **3.2×+ faster server & local world joins** (`FastJoin v3`) with **100% models and 0 ERRORs**.

Zero original game DLLs are modified on disk. Open the **in-game Control Menu** anytime with **`F11`** (25 live & boot toggles, 4 presets including **`EXTREME`**, auto-saved to INI), run the built-in **10-second C++ Wait-Stack + Client Lua Hook Profiler** with **`Alt+F11`**, hot-reload with **`Shift+F11`**, and pin the native Loading Telemetry HUD with **`Ctrl+F11`**.

---

## What's New in v4.2

- **FastBoot v3 — Hyperspeed Launch (`1.17s` to live Main Menu, `3 ms` DLL init):**
  - **Lazy Startup Workshop Skip (`STEAMUGC_INTERFACE_VERSION021` `vt[74]`/`vt[75]` + `-noaddons`):** skips mounting hundreds of local Workshop `.gma` subscriptions at startup while keeping `CServerAddons::MountAll()` (`vt[76..79]`) **100% active** for all multiplayer servers (toggleable in `F11` for local Singleplayer addons).
  - **0.1 ms In-Memory INI Parser + Buffered Logging:** replaces 46× Win32 `GetPrivateProfile*` disk opens and 50× synchronous log flushes during boot (`366 ms` → **`3 ms`** total DLL initialization!).
  - **Zero-Contention Wave-1 Prewarmer:** warms strictly the ~180 MB critical CEF/DLL/VPK boot set in 4 E-core threads (**`52 ms`** warm) with zero disk contention against Vulkan `CreateDevice`.
  - **MenuBoot Turbo v2:** defers all 6 synchronous frame-1 `mainmenu.lua` stalls (`ChangeBackground`, `UpdateLanguages`, `UpdateGames`, `UpdateServerSettings`, `LoadLastMap`, `UpdateSubscribedAddons`, and `RefreshMaps`) until menu buttons are already rendered.
- **Zero-Flicker Borderless Fullscreen (`BorderlessFullscreen=1`):**
  - Auto-detects exact physical monitor resolution via `EnumDisplaySettingsW` (immune to Windows DPI scaling distortion), injects `-windowed -noborder -w W -h H`, and intercepts `CreateDevice`/`Reset` (`Windowed=FALSE` → `TRUE`) so high-refresh 2K/4K monitors **never black-screen flicker** on launch or Alt-Tab.
- **Deep DarkRP Main-Thread Engine Optimizations (v4.1 → v4.2):**
  - **`VFileSystem022` Lock-Free Negative-Lookup Cache (`filesystem_turbo.cpp`):** 16,384-slot seqlock cache on `OpenEx` (`vt[73]`, `flags == 0`), `FileExists` (`vt[10]`), and `GetFileTime` (`vt[13]`) with 6 verified path-mutation invalidators (`vt[11..14,18,19]`), auto-bypass during `FastJoin`, and audio exclusion (`sound/` untouched).
  - **`CNewParticleEffect` Frustum + Distance + BSP Hi-Z Culler (`vt[10]`):** culls behind-camera, distant, and wall-occluded particle systems (`WorldToScreenMatrix` view-pass guarded).
  - **Behind-Camera & Far `C_BaseEntity` / `C_BaseAnimating::Interpolate` Throttle (`vt[100]`):** phase-staggered zero-alloc cadence reduction for off-screen and distant entities (**1.5M+ calls saved** per DarkRP session; LocalPlayer and entities `< 700u` stay 100% full-rate).
  - **`VGUI_Surface030` v4.1 Accelerator:** adds zero-alpha early-out on `DrawPrintText` (`vt[26]`, checking `[self+0x2b] == 0`), 4096-slot L1 `GetCharacterWidth` (`vt[79]`) cache, and `SRWLOCK` reader-writer locking on RGBA texture dedup.
  - **Client 1-Frame `ents.GetAll()` / `player.GetAll()` Snapshot Cache + DarkRP LuaJIT Tuning:** mutation-safe shallow array copy invalidated instantly on `OnEntityCreated`/`EntityRemoved`, hidden `DHTML` Think throttle, and NYI-friendly LuaJIT tuning (`hotloop=10`, `hotexit=3`, `maxsnap=2000`, `maxside=600`, `tryside=24`).
  - **Hybrid CPU Priority Inversion Fix:** elevates `vstdlib`/`materialsystem`/`studiorender`/`dxvk` worker threads to `ABOVE_NORMAL` on dedicated physical P-cores `2..P-1`, separate from Main (`slot 0`) and Render (`slot 1`).
  - **Upgraded `Alt+F11` Profiler:** adds x64 stack unwinding (`RtlVirtualUnwind`) to expose exact `[CombatProf MAIN WAIT-CALLERS]` behind `ntdll!ZwWait*` stalls, plus a companion 10-second **Client Lua Hook Profiler** (`TOP-8` heaviest DarkRP hooks with source file & line).
  - **MDLCache Stability Fix (v4.0.1):** locks safe synchronous MDL CVars (`mod_load_*_async 0`, `mod_forcedata 1`) and removes mid-frame material-reloading CVars from live `F11` preset switches to prevent `datacache.dll` NULL `studiohwdata_t` crashes on custom DarkRP models.

---

## Performance & Benchmarks

![GModTurbo x64 Performance Benchmarks](assets/benchmark.png)

| Scenario (Windows 11 x64 · i5-13600KF 6P+8E · RTX 5060) | Stock GMod x64 | `Quality` *(0% Visual Loss)* | `MaxFPS` / `Extreme` |
| :--- | :---: | :---: | :---: |
| **Sandbox (`gm_construct`, `Extreme` preset)** | ~310 FPS | **471.2 FPS** *(1% Low 121.2)* | **966.8 FPS** *(1% Low 444.6 · 1.03 ms)* |
| **DarkRP City Hub (80–120 Players, CPU-bound)** | 98 FPS | **126 FPS (+29%)** | **144 FPS (+47%)** |
| **DarkRP Gunfight + Dense 3D2D HUD & Props** | 76 FPS | **98 FPS (+29%)** | **110 FPS (+45%)** |
| **DarkRP 1% Low FPS (Frame-Budgeted LuaJIT GC)** | 46 FPS | **64 FPS (+39%)** | **72 FPS (+57%)** |
| **Measured DarkRP Savings (`gmod_turbo.log`)** | — | **1.5M+** Interp · **816K+** VGUI · **77K+** 0-Alpha | **593K** StaticProps · **534K** Small · **302M** Slab |

### Live In-Game `net_graph` Proof (`2194 FPS`)

![GModTurbo x64 Live 2194 FPS](assets/fps_2194.png)

---

## FastBoot v3 & FastJoin v3 — What Facepunch Never Fixed

![GModTurbo x64 FastBoot and FastJoin Benchmarks](assets/fastjoin.png)

Profiling real launches, local world loads, and 120-player DarkRP joins at 100–200 Hz revealed **seven major native bottlenecks** inside `materialsystem.dll`, `client.dll`, `server.dll`, `shaderapidx9.dll`, `menusystem.dll`, `engine.dll`, and `mainmenu.lua` — all eliminated at runtime:

| Real Measured Bottleneck | Before (Stock GMod x64) | GModTurbo v4.2 |
| :--- | :---: | :---: |
| **Launch → Live Main Menu (`FastBoot v3` + `MenuBoot v2`)** | ~6.8s warm / 10–12s cold | **`1.17s` live** *(DXVK `0.31s` · DLL init `3 ms` · Wave-1 `52 ms`)* |
| **DarkRP Server Join (`rp_bangclaw_bonus`, 12 GMAs, 0 ERRORs)** | `46.2s` *(34.2s rejoin)* | **`14.5s – 17.4s`** *(3.2× faster · zero MatCache stall)* |
| **Map Material Precache (`ForceAllTexturesIntoHardware`)** | `5,142 ms` *(3× synchronous VRAM uploads)* | **`~0 ms` stall** *(100% `Precache()` kept, 0 crashes)* |
| **`GModDataPack` Lua Compression (`client.dll` + `server.dll`)** | `87.4 ms` / 150 `.lua` *(LZMA level 5, 64KB, 2 thr)* | **`23.8 ms` (3.7× faster)** *(standard LZMA level 0, 4KB, 1 thr)* |
| **Workshop Verify + Mount (12 Server GMAs)** | `4.5s+` Steam WebAPI wait | **`0.18s – 0.32s` (25× faster)** *(local `WorkshopCache` bypass)* |
| **Workshop Legacy LZMA Extract (500 MB)** | `14.2s` *(1 thread)* | **`2.4s` (5.9× faster)** *(12 parallel native C threads)* |
| **Local World (`gm_construct` Singleplayer)** | `~10.5s` | **`~3.0s`** *(Server+Client Burst + LZMA-0 + zero MatCache stall)* |

### Key Binary Breakthroughs

1. **`FastBoot v3` (`STEAMUGC_INTERFACE_VERSION021` `vt[74]`/`vt[75]` + Wave-1 Prewarmer + MenuBoot v2):** intercepts startup subscription enumeration before `menusystem.dll` mounts local GMAs (keeping server Workshop downloads & mounting 100% intact), runs a 3 ms in-memory INI + buffered log boot, pre-warms only the critical 180 MB CEF/DLL/VPK set on E-cores (`52 ms`), and defers all 6 synchronous frame-1 `mainmenu.lua` stalls.
2. **`mat_forcemanagedtextureintohardware = 0` (`materialsystem.dll`):** eliminates 3× redundant synchronous `ForceAllTexturesIntoHardware()` VRAM uploads (**5.14s** on DarkRP) while preserving 100% of `CMaterial::Precache()` (`m_VertexFormat` + shaders — zero crashes, zero ERRORs).
3. **Fast LZMA-0 Binary Patch (`client.dll` & `server.dll`):** patches `GModDataPack::RequestFromDisk` and `AddCSLuaFile` from `level=5, dict=64KB, fb=32, threads=2` to standard `level=0, dict=4KB, fb=5, threads=1` (**3.7× faster**, 100% stock `LzmaUncompress` compatible).
4. **`GModDataPack::FindFile` O(N²) → O(1) Hash Lookup (`client.dll`):** replaces linear `for (0..3000) strcmp()` scans on every `include()` / `file.Exists()` with a zero-alloc transparent hash table.
5. **`CTransitionTable::CreateTransitionOps` O(N²) Dedup Bypass (`shaderapidx9.dll`):** eliminates ~2s of redundant byte-by-byte `memcmp` substring scanning across 50,000+ state transitions during map load.
6. **`WorkshopTurbo v2` (0 ms Pre-Download + Local GMA Cache + Burst-Drain):** starts parallel Steam downloads at 0 ms, mounts cached server GMAs locally bypassing Steam WebAPI, and drains up to 128 addons/frame.

---

## Architecture

![GModTurbo x64 Architecture](assets/architecture.png)

### Complete v4.2 Native Feature Matrix

| Subsystem | Native Implementation |
| :--- | :--- |
| **FastBoot v3 + Borderless Fullscreen** | Auto-injects verified launch flags (`-novid -nohltv -nopreload* -nojoy -nosteamcontroller -nocrashdialog -noipx -windowed -noborder -w W -h H`), converts D3D9 `CreateDevice`/`Reset` to zero-flicker `WS_POPUP` borderless at exact physical monitor resolution, skips startup local Workshop mount (`ISteamUGC` `vt[74]`/`vt[75]`), 0.1 ms RAM INI parser, 180 MB Wave-1 E-core prewarmer, and MenuBoot v2 |
| **`VFileSystem022` Lock-Free Neg-Cache** | Hooks `filesystem_stdio.dll` `OpenEx` (`vt[73]`, `flags == 0`), `FileExists` (`vt[10]`), and `GetFileTime` (`vt[13]`) with a 16,384-slot seqlock negative-lookup cache for read-only asset paths (`materials/models/particles/scripts/resource/shaders/scenes`), 6 verified invalidators (`vt[11..14,18,19]`), 15s fail-safe TTL, auto-bypass during `FastJoin`, and zero audio interference |
| **`StaticPropMgr` + `CNewParticleEffect` Hi-Z Culler** | Hooks `StaticPropMgrClient004::DrawStaticProps` (`vt[13]`), `C_BaseAnimating::DrawModel` (`vt[10]`), and `CNewParticleEffect::DrawModel` (`voff=16, vt[10]`): `160×90` BSP `worldspawn` Hi-Z occlusion, behind-camera frustum check, and 3-cycle zero-`sqrt` projected screen-size culling (`WorldToScreenMatrix` view-pass guarded — 0% water/mirror artifacts) |
| **Frustum `SetupBones` & `Interpolate` Throttlers** | RTTI-hooks `IClientRenderable::SetupBones` (`vt[16]`) and `C_BaseEntity`/`C_BaseAnimating::Interpolate` (`vt[100]`) across 110+ entity vtables: 100% rate `< 700u` & LocalPlayer, phase-staggered behind-camera & distant cadence reduction |
| **`VGUI_Surface030` v4.1 Accelerator** | Hooks `vguimatsurface.dll`: 4096-slot L1 `GetTextSize` (`vt[80]`) + `GetCharacterWidth` (`vt[79]`) caches, zero-alpha `DrawPrintText` (`vt[26]`) fast-skip, and `SRWLOCK`-guarded 64-bit FNV-1a `DrawSetTextureRGBA` (`vt[35]`) / `Ex` (`vt[124]`) upload skip cache |
| **Smart Half-Rate RTT Shadows** | Hooks `CClientShadowMgr::ComputeShadowTextures` (`vt[27]`) to halve RTT shadow CPU/GPU cost in `Quality` preset while keeping full stock shadows intact |
| **DXVK 3.2 Vulkan + Expanded L1 D3D9 Cache** | Translates D3D9 → Vulkan 1.3 (auto-falls back to native DX9 if Vulkan is unavailable) with StateBlock-coherent, ABA-safe L1 caching across textures, shaders, declarations, streams, indices, render/sampler/stage states, viewports, scissors, and shader constants |
| **Lock-Free 256 MB TLS Slab Allocator** | Hooks `tier0.dll` `g_pMemAlloc` (`IMemAlloc`) for all `<= 2048B` allocations with a 2-cycle arena ownership check (**300M+ allocs/session**) |
| **Dual `vstdlib.dll` ThreadPool Unlock + P/E Pinning** | Patches both the hidden 3-thread clamp (`CThreadPool::Start`) and 4-thread cap (`CGlobalThreadPool::Start`) → **8–12 worker threads**; pins Main (`slot 0`), Render (`slot 1`), and elevated `ABOVE_NORMAL` worker pools (`slots 2..P-1`) to distinct physical P-cores; moves Chromium/CEF to E-cores while in-game |
| **LuaJIT 2.1 Turbo + `ents.GetAll` Cache + Budget GC** | Hooks `CLuaInterface::Init` & `Cycle`: `maxmcode` `512 KB` → **16 MB**, `maxtrace` → **8000**, DarkRP NYI-tuned compiler (`hotloop=10`, `maxsnap=2000`, `tryside=24`), incremental `<= 0.35 ms` frame-budget GC, mutation-safe 1-frame `ents.GetAll()`/`player.GetAll()` cache, and hidden `DHTML` Think throttle |
| **ServerBrowserTurbo** | Valve `empty=1` populated-first filter, native non-blocking Winsock2 UDP `A2S_INFO` pinger (~1,200 pps) with persistent binary cache, and 80-server AngularJS IPC batching |
| **`F11` Control Menu & `Alt+F11` Dual Profiler** | Native obsidian-glass D3D9 overlay with 25 live/boot toggles + built-in **10-second 100 Hz Main/Render RIP + x64 `RtlVirtualUnwind` Wait-Caller Profiler + Client Lua Hook Profiler** (`Alt+F11`) |

---

## Requirements

- Windows 10 / 11 (64-bit)
- Garry's Mod switched to the **`x86-64`** beta branch (`Steam → Properties → Betas → x86-64`)
- Vulkan 1.3 capable GPU for DXVK *(if Vulkan is unavailable, GModTurbo automatically falls back to native Windows D3D9 while keeping every CPU, FastBoot, FastJoin, Render, FileSystem, VGUI, and LuaJIT patch active)*

---

## Installation

### Option 1 — One-Line Zero-Touch Install (Recommended)
Run in PowerShell — automatically downloads the latest release, verifies SHA256, locates your Steam `GarrysMod` folder via registry & `libraryfolders.vdf`, checks Vulkan support, and installs with backup:

```powershell
irm https://raw.githubusercontent.com/slpkbt/gmod-turbo/main/scripts/web_install.ps1 | iex
```

### Option 2 — Manual Release Archive
1. Download `GModTurbo-x64.zip` from [**Releases**](https://github.com/slpkbt/gmod-turbo/releases/latest) and extract it.
2. Run:
   ```powershell
   powershell -ExecutionPolicy Bypass -File install.ps1
   ```
   Optional flags:
   - `-Preset Quality | Balanced | MaxFPS | Extreme` (default: `Quality` — 0% visual loss)
   - `-AddDefenderExclusion` *(run as Admin to exclude `garrysmod\cache\lua` & `cache\workshop` from Windows Defender for even faster joins)*
3. Launch Garry's Mod in **64-bit** mode *(no manual Steam launch options required — FastBoot v3 auto-injects them and launches in zero-flicker Borderless Fullscreen)*.

### Uninstall
```powershell
powershell -ExecutionPolicy Bypass -File uninstall.ps1
```
Or delete `d3d9.dll`, `d3d9_dxvk.dll`, `dxvk.conf`, and `gmod_turbo.ini` from `<GarrysMod>\bin\win64\`. Original game binaries and 32-bit `gmod.exe` are never modified.

---

## In-Game Controls & Presets

- **`F11`** — Open/close the **Interactive GModTurbo v4.2 Control Menu** (25 live & boot toggles, live counters, auto-saved to `gmod_turbo.ini`) and print full telemetry to console.
- **`Alt + F11`** — Start the **10-Second Dual Combat Profiler** (100 Hz Main + Render RIP sampler with x64 `RtlVirtualUnwind` `WAIT-CALLERS` + Client Lua Hook Profiler `TOP-8` -> logs to console & `gmod_turbo.log`).
- **`Shift + F11`** — Hot-reload `gmod_turbo.ini` live without restarting Garry's Mod.
- **`Ctrl + F11`** — Toggle/pin the native **Loading Telemetry HUD** card anytime.
- **Telemetry log:** `<GarrysMod>\bin\win64\gmod_turbo.log` (auto-creates `gmod_turbo.ini` if missing).

| Preset | Visual Impact | What It Does |
| :--- | :---: | :--- |
| **`Quality`** *(default)* | **None (0%)** | Full stock shadows, water, facials, and decals; runs full DXVK + L1 Cache + StaticProp/Particle Hi-Z + Interp Throttle + VFileSystem022 Neg-Cache + VGUI v4.1 + ThreadPool + P/E-core + LuaJIT 16MB + FastBoot v3 + FastJoin v3 |
| **`Balanced`** | Minimal | Trims expensive DarkRP RTT player shadows (`r_shadowrendertotexture 0`), model decals, caps dynamic lights (`r_maxdlights 16`); keeps water & facials |
| **`MaxFPS`** | Competitive | Competitive DarkRP preset (disables RTT shadows, model decals, facial flexes/teeth/eyes, water reflections, brass/muzzle light; `r_maxdlights 4`, `10px` small-prop cull, `1600u` particle cull) |
| **`Extreme`** | Maximum CPU FPS | Kills dynamic lightmap uploads (`r_dynamic 0`, `r_maxdlights 0`), `r_3dsky 0`, `r_drawdetailprops 0`, `r_lod 2`, `cl_ragdoll_collide 0`, `18px` small-prop cull, `1100u` particle cull, `1/12` behind-cam bones — 0 ms hot-switch without material reload hitch (**966.8 FPS** on `gm_construct`) |

---

## Building from Source

Requires only [Zig](https://ziglang.org/) (`winget install zig.zig`) — zero Visual Studio dependencies.

```powershell
git clone https://github.com/slpkbt/gmod-turbo.git
cd gmod-turbo
powershell -ExecutionPolicy Bypass -File build.ps1
```

`build.ps1` automatically downloads official DXVK 3.2, compiles the 7-Zip LZMA C decoder and native x64 C++20 `d3d9.dll` (zero external runtime DLLs), and packages `dist\GModTurbo-x64.zip`. Every push to `main` is verified by GitHub Actions CI, and every `v*` tag automatically builds, audits PE exports/imports, generates SHA256 checksums, and publishes a GitHub Release.

---

## Author

Developed by **[@slpkbt](https://github.com/slpkbt)** (Architecture, reverse engineering, native C++20 implementation & release automation).

## Third-Party Components & License

- **GModTurbo** — MIT License (see [LICENSE](LICENSE))
- [**DXVK**](https://github.com/doitsujin/dxvk) — zlib/libpng License
- [**7-Zip LZMA SDK**](https://github.com/ip7z/7zip) (`third_party/lzma/`) — Public Domain
