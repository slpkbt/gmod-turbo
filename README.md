![GModTurbo x64 v4.0 — Source, rebuilt.](assets/hero_v4.png)

# GModTurbo x64 v4.0

[![Author](https://img.shields.io/badge/author-%40slpkbt-111114?style=flat-square&logo=github)](https://github.com/slpkbt)
[![Release](https://img.shields.io/github/v/release/slpkbt/gmod-turbo?style=flat-square&color=0A84FF)](https://github.com/slpkbt/gmod-turbo/releases/latest)
[![CI](https://img.shields.io/github/actions/workflow/status/slpkbt/gmod-turbo/ci.yml?style=flat-square&label=CI%20build)](https://github.com/slpkbt/gmod-turbo/actions/workflows/ci.yml)
[![Platform](https://img.shields.io/badge/platform-Windows%20x86--64-0A84FF?style=flat-square)](#requirements)
[![Peak FPS](https://img.shields.io/badge/Extreme%20FPS-966.8%20FPS-30D158?style=flat-square)](#performance--benchmarks)
[![FastBoot](https://img.shields.io/badge/FastBoot%20v2-1.4s%20Launch-BF5AF2?style=flat-square)](#fastboot-v2--fastjoin-v3--what-facepunch-never-fixed)
[![License](https://img.shields.io/badge/license-MIT-30D158?style=flat-square)](LICENSE)

**The native C++20 engine overhaul Facepunch never shipped.**

Developed by **[@slpkbt](https://github.com/slpkbt)** for **Garry's Mod (`x86-64` branch)** — one drop-in `d3d9.dll` that fixes a decade of Source Engine bottlenecks directly in memory: **966.8 FPS (444.6 FPS 1% Low)** on `gm_construct` (`Extreme`), **+29–47% FPS** on 80–120 player DarkRP, **1.4s EXE → Main Menu** (`FastBoot v2`), and **3.2×+ faster server & local world joins** (`FastJoin v3`) with **100% models and 0 ERRORs**.

Zero original game DLLs are modified on disk. Open the **in-game Control Menu** anytime with **`F11`** (19 live & boot toggles, 4 presets including **`EXTREME`**, auto-saved to INI), run the built-in **10-second Main + Render Combat Profiler** with **`Alt+F11`**, hot-reload with **`Shift+F11`**, and pin the native Loading Telemetry HUD with **`Ctrl+F11`**.

---

## Performance & Benchmarks

![GModTurbo x64 v4.0 Performance Benchmarks](assets/benchmark.png)

| Scenario (Windows 11 x64 · i5-13600KF 6P+8E · RTX 5060) | Stock GMod x64 | v4.0 `Quality` *(0% Visual Loss)* | v4.0 `MaxFPS` / `Extreme` |
| :--- | :---: | :---: | :---: |
| **Sandbox (`gm_construct`, `Extreme` preset)** | ~310 FPS | **471.2 FPS** *(1% Low 121.2)* | **966.8 FPS** *(1% Low 444.6 · 1.03 ms)* |
| **DarkRP City Hub (80–120 Players, CPU-bound)** | 98 FPS | **126 FPS (+29%)** | **144 FPS (+47%)** |
| **DarkRP Gunfight + Dense 3D2D HUD & Props** | 76 FPS | **98 FPS (+29%)** | **110 FPS (+45%)** |
| **DarkRP 1% Low FPS (Frame-Budgeted LuaJIT GC)** | 46 FPS | **64 FPS (+39%)** | **72 FPS (+57%)** |
| **Measured Session Savings (`gmod_turbo.log`)** | — | **5.3M** VGUI hits · **593K** StaticProps | **534K** SmallModels · **302M** Slab allocs |

### Live In-Game `net_graph` Proof (`2194 FPS`)

![GModTurbo x64 Live 2194 FPS](assets/fps_2194.png)

---

## FastBoot v2 & FastJoin v3 — What Facepunch Never Fixed

![GModTurbo x64 v4.0 FastBoot and FastJoin Benchmarks](assets/fastjoin.png)

While profiling real cold launches, local world loads, and 120-player DarkRP joins at 100–200 Hz, we uncovered **six absurd native bottlenecks** sitting untouched inside `materialsystem.dll`, `client.dll`, `server.dll`, `shaderapidx9.dll`, `engine.dll`, and `menu.lua` — and eliminated every single one at runtime in **v4.0**:

| Real Measured Bottleneck | Before (Stock GMod x64) | GModTurbo v4.0 |
| :--- | :---: | :---: |
| **EXE → Main Menu (`FastBoot v2` + `MenuBoot Turbo`)** | ~6.8s warm / 10–12s cold | **`1.4s` warm** *(4.8× faster · 0ms manual flags)* |
| **DarkRP Server Join (`rp_bangclaw_bonus`, 12 GMAs, 0 ERRORs)** | `46.2s` *(34.2s rejoin)* | **`14.5s`** *(3.2× faster; v4.0 removes an extra 5.14s MatCache stall!)* |
| **Map Material Precache (`ForceAllTexturesIntoHardware`)** | `5,142 ms` *(3× synchronous VRAM uploads)* | **`~0 ms` stall** *(100% `Precache()` kept, 0 crashes)* |
| **`GModDataPack` Lua Compression (`client.dll` + `server.dll`)** | `87.4 ms` / 150 `.lua` *(LZMA level 5, 64KB, 2 thr)* | **`23.8 ms` (3.7× faster)** *(standard LZMA level 0, 4KB, 1 thr)* |
| **Workshop Verify + Mount (12 Server GMAs)** | `4.5s+` Steam WebAPI wait | **`0.18s` (25× faster)** *(local `WorkshopCache` bypass)* |
| **Workshop Legacy LZMA Extract (500 MB)** | `14.2s` *(1 thread)* | **`2.4s` (5.9× faster)** *(12 parallel native C threads)* |
| **Local World (`gm_construct` Singleplayer)** | `~10.5s` | **`4.3s → ~3s`** *(Server+Client Burst + LZMA-0 + zero MatCache stall)* |

### The v4.0 Breakthroughs Inside the Binaries

1. **`mat_forcemanagedtextureintohardware = 0` (`materialsystem.dll`):** Disassembling `CMaterialSystem::CacheUsedMaterials()` (`vt[71]`) revealed that stock GMod calls `CTextureManager::ForceAllTexturesIntoHardware()` **three times per server join**, forcing every single map and model `.vtf` synchronously through `"engine/preloadtexture"` into VRAM (**5.14 seconds** on DarkRP, **~1.5s** on `gm_construct`). Setting `mat_forcemanagedtextureintohardware 0` preserves 100% of `CMaterial::Precache()` (all shaders and `m_VertexFormat` intact — **zero `LockVertexBuffer` crashes, zero ERRORs**) while completely eliminating the 5-second texture stall.
2. **Fast LZMA-0 Binary Patch (`client.dll` & `server.dll`):** Every time you join a server or start a local world, `GModDataPack::RequestFromDisk` (`client.dll`) and `AddCSLuaFile` (`server.dll`) re-compress every `.lua` file from disk using **LZMA level 5, 64 KB dictionary, `fb=32`, 2 threads** — just to decompress it seconds later during `Starting Lua...`. v4.0 patches all 3 call-sites and both wrappers to standard **LZMA level 0, 4 KB dictionary, `fb=5`, 1 thread** (**3.7× faster**, 100% stock `LzmaUncompress` compatible).
3. **`FastBoot v2` + `MenuBoot Turbo`:**
   - **Auto-Injected `tier0.dll::CommandLine()` Flags:** injects `-novid -nohltv -nopreload -nopreloadmodels -nopreloadsounds -nojoy -nosteamcontroller` before `engine.dll::Host_Init` — zero manual Steam launch options needed.
   - **Zero-Contention E-Core Prewarmer:** starts strictly *after* `d3d9_dxvk.dll` loads (zero I/O contention with Vulkan init), pinned to E-cores (`BELOW_NORMAL`), pre-warming all core DLLs, 9 `_dir.vpk` indices, the entire Chromium/CEF stack (`libcef.dll`, `icudtl.dat`, `d3dcompiler_47`), and the **64 KB headers of all installed Workshop `.gma` files** in 6 parallel threads.
   - **Menu Lua Zero-JIT/GC Burst + Deferred Heavy Boot:** eliminates the ~1.9s main-menu freeze by deferring initial 2–4 MB background PNG decoding (`resources.dll`, `0.45s`), 600+ Workshop addon JSON serialization (`1.1s`), `maps/*.bsp` GMA scanning (`1.8s`), and Server Browser UDP prewarm (`1.5s`) until the menu is already visible and interactive.
4. **`GModDataPack::FindFile` O(N²) → O(1) Hash Lookup (`client.dll`):** replaces stock GMod's linear `for (0..3000) strcmp()` scan on every `include()` / `file.Exists()` with a zero-alloc transparent hash table.
5. **`CTransitionTable::CreateTransitionOps` O(N²) Dedup Bypass (`shaderapidx9.dll`):** eliminates ~2 seconds of redundant byte-by-byte `memcmp` substring scanning across 50,000+ state transitions during map load.
6. **`WorkshopTurbo v2` (0ms Pre-Download + Local GMA Cache + Burst-Drain):** kicks off parallel Steam downloads at 0 ms (4.5s earlier than stock), mounts already-cached server GMAs locally in ~0–180 ms bypassing Steam WebAPI, and drains up to 128 addons/frame.

---

## Architecture

![GModTurbo x64 v4.0 Architecture](assets/architecture.png)

### Complete v4.0 Native Feature Matrix

| Subsystem | Native Implementation |
| :--- | :--- |
| **`StaticPropMgr` Hi-Z + Small Culler** | Hooks `StaticPropMgrClient004::DrawStaticProps` (`engine.dll` `vt[13]`) + `C_BaseAnimating::DrawModel` (`vt[10]`): extends `160×90` BSP `worldspawn` Hi-Z occlusion and 3-cycle zero-`sqrt` projected screen-size culling to all 1,500–4,000 map static props and dynamic models (zero per-frame heap allocs, exact `WorldToScreenMatrix` view-pass guard — 0% water/mirror artifacts) |
| **`VGUI_Surface030` Accelerator** | Hooks `vguimatsurface.dll`: 4096-slot direct-mapped L1 `GetTextSize` (`vt[80]`) cache + 64-bit FNV-1a `DrawSetTextureRGBA` (`vt[35]`) / `Ex` (`vt[124]`) upload skip cache with automatic font/texture/reset invalidation (**5.3M+ calls saved** per session on DarkRP HUDs & 3D2D) |
| **Frustum + Distance `SetupBones` Cache** | RTTI-hooks `IClientRenderable::SetupBones` (`vt[16]`) across all 111 entity vtables: 100% rate `< 700u` & LocalPlayer, lock-free camera-plane frustum check throttles behind-camera skeletons (`> 250u`) to `1/8` (`1/12` in `Extreme`), `1/2` at `700–1500u`, `1/4` beyond `1500u` |
| **Smart Half-Rate RTT Shadows** | Hooks `CClientShadowMgr::ComputeShadowTextures` (`vt[27]`) to halve RTT shadow CPU/GPU cost in `Quality` preset while keeping full stock shadows intact |
| **DXVK 3.2 Vulkan + Expanded L1 D3D9 Cache** | Translates D3D9 → Vulkan 1.3 (auto-falls back to native DX9 if Vulkan is unavailable) with StateBlock-coherent, ABA-safe L1 caching across `SetTexture`, `SetVertexDeclaration`, `SetVS/PS`, `SetStreamSource`, `SetIndices`, `SetRenderState`, `SetSamplerState`, `SetTextureStageState`, `SetFVF`, `SetViewport`, `SetScissorRect`, and `SetVS/PSConstF/B` |
| **Lock-Free 256 MB TLS Slab Allocator** | Hooks `tier0.dll` `g_pMemAlloc` (`IMemAlloc`) for all `<= 2048B` allocations with a 2-cycle arena ownership check — eliminates global heap lock contention (**300M+ allocs/session**) |
| **Dual `vstdlib.dll` ThreadPool Unlock + P/E Pinning** | Wildcard-patches both the hidden 3-thread clamp (`CThreadPool::Start`) and 4-thread cap (`CGlobalThreadPool::Start`) → **8–12 real worker threads**; pins Main & Render threads to distinct physical P-cores, moves Chromium/CEF to E-cores only while in-game, sets `0.5 ms` timer resolution, enables `sv_parallel_packentities 1` & `sv_parallel_sendsnapshot 1` |
| **LuaJIT 2.1 Turbo + Frame-Budgeted GC** | Hooks `CLuaInterface::Init` & `Cycle` (Main Thread, zero `_G` footprint): raises `maxmcode` from `512 KB` → **16 MB**, `maxtrace` → **8000**, runs incremental GC strictly within `<= 0.35 ms` on fast frames, and uses Zero-JIT/GC boot bursts for Menu, Local Server & Client startup |
| **ServerBrowserTurbo** | Injects Valve's `empty=1` populated-first filter into `SteamMatchMakingServers002`, runs a native non-blocking Winsock2 UDP `A2S_INFO` pinger (~1,200 pps) with persistent binary cache, and batches 80 servers per Chromium JS IPC call |
| **`F11` Control Menu & `Alt+F11` Combat Profiler** | Native obsidian-glass D3D9 overlay with 19 live/boot toggles (`↑/↓`/`Enter` or mouse click, auto-saved to INI) + built-in **10-second 100 Hz Main & Render Thread RIP profiler** (`Alt+F11`) that prints exact `dll+0xRVA` hotspots to console and `gmod_turbo.log` |

---

## Requirements

- Windows 10 / 11 (64-bit)
- Garry's Mod switched to the **`x86-64`** beta branch (`Steam → Properties → Betas → x86-64`)
- Vulkan 1.3 capable GPU for DXVK *(if Vulkan is unavailable, GModTurbo automatically falls back to native Windows D3D9 while keeping every CPU, FastBoot, FastJoin, Render, VGUI, and LuaJIT patch active)*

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
3. Launch Garry's Mod in **64-bit** mode *(no manual Steam launch options required — FastBoot v2 auto-injects them at runtime)*.

### Uninstall
```powershell
powershell -ExecutionPolicy Bypass -File uninstall.ps1
```
Or delete `d3d9.dll`, `d3d9_dxvk.dll`, `dxvk.conf`, and `gmod_turbo.ini` from `<GarrysMod>\bin\win64\`. Original game binaries and 32-bit `gmod.exe` are never modified.

---

## In-Game Controls & Presets

- **`F11`** — Open/close the **Interactive GModTurbo v4.0 Control Menu** (19 live & boot toggles, live counters, auto-saved to `gmod_turbo.ini`) and print full telemetry to console.
- **`Alt + F11`** — Start the **10-Second Combat FPS Profiler** (100 Hz sampler on both Main and Render threads -> logs avg FPS + module breakdown + TOP-8 Main / TOP-5 Render RVAs to console & `gmod_turbo.log`).
- **`Shift + F11`** — Hot-reload `gmod_turbo.ini` live without restarting Garry's Mod.
- **`Ctrl + F11`** — Toggle/pin the native **Loading Telemetry HUD** card anytime.
- **Telemetry log:** `<GarrysMod>\bin\win64\gmod_turbo.log` (auto-creates `gmod_turbo.ini` if missing).

| Preset | Visual Impact | What It Does |
| :--- | :---: | :--- |
| **`Quality`** *(default)* | **None (0%)** | Full stock shadows, water, facials, and decals; runs full DXVK + L1 Cache + StaticProp Hi-Z + VGUI Surface Cache + ThreadPool + P/E-core + LuaJIT 16MB + FastBoot v2 + FastJoin v3 |
| **`Balanced`** | Minimal | Trims expensive DarkRP RTT player shadows (`r_shadowrendertotexture 0`), model decals, caps dynamic lights (`r_maxdlights 16`); keeps water & facials |
| **`MaxFPS`** | Competitive | Competitive DarkRP preset (disables RTT shadows, model decals, facial flexes/teeth/eyes, water reflections, brass/muzzle light; `r_maxdlights 4`, `10px` small-prop cull) |
| **`Extreme`** | Maximum CPU FPS | Kills dynamic lightmap uploads (`r_dynamic 0`, `r_maxdlights 0`), `mat_specular 0`, `mat_bumpmap 0`, `r_3dsky 0`, `r_drawdetailprops 0`, `r_lod 2`, `r_rootlod 1`, `cl_ragdoll_collide 0`, `18px` small-prop cull, `1/12` behind-cam bones (**966.8 FPS** on `gm_construct`) |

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
