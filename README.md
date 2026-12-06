# GModTurbo x64 v3.5

[![Author](https://img.shields.io/badge/author-%40slpkbt-24292f?style=flat-square&logo=github)](https://github.com/slpkbt)
[![Release](https://img.shields.io/github/v/release/slpkbt/gmod-turbo?style=flat-square&color=1f6feb)](https://github.com/slpkbt/gmod-turbo/releases/latest)
[![CI](https://img.shields.io/github/actions/workflow/status/slpkbt/gmod-turbo/ci.yml?style=flat-square&label=CI%20build)](https://github.com/slpkbt/gmod-turbo/actions/workflows/ci.yml)
[![Platform](https://img.shields.io/badge/platform-Windows%20x86--64-0078D6?style=flat-square)](#requirements)
[![FPS Gain](https://img.shields.io/badge/FPS%20boost-%2B20%E2%80%9345%25-238636?style=flat-square)](#performance--benchmarks)
[![FastJoin](https://img.shields.io/badge/FastJoin-3.2x%20Faster%20Spawn-e11d48?style=flat-square)](#fastjoin-v35--what-facepunch-never-fixed)
[![License](https://img.shields.io/badge/license-MIT-green?style=flat-square)](LICENSE)

A native C++20 drop-in performance & loading optimizer for **Garry's Mod (`x86-64` branch)** developed by **[@slpkbt](https://github.com/slpkbt)**. Engineered for heavy multiplayer servers (DarkRP, 80–120 players, 500–800 draw calls/frame, hundreds of addons, and thousands of Lua files) — delivering **+20–45% higher FPS**, **up to 3.2x faster server joins with 100% models & 0 ERRORs** (`46.2s → 14.5s` on packed DarkRP; `4.3s` local world), **smoother 1% Low frametimes**, **accelerated EXE-to-Menu FastBoot**, and **up to 5.9x faster Workshop extraction** with **zero visual quality loss** out of the box.

Zero original game DLLs are modified on disk. Install in one command, open the **in-game Control Menu** anytime with **`F11`** (live toggles + `FastJoin Mode: NORMAL / HYPER / ABSURD` + boot-only patches clearly badged, auto-saved to INI), hot-reload with **`Shift+F11`**, pin the Loading Telemetry HUD with **`Ctrl+F11`**, and uninstall cleanly anytime.

---

## FastJoin v3.5 — What Facepunch Never Fixed

While profiling real DarkRP server joins at 40 Hz, we uncovered **three brutal O(N²) & single-frame bottlenecks** sitting right inside Garry's Mod's native binaries (`client.dll` and `shaderapidx9.dll`) that Facepunch still hasn't fixed after years of updates — and patched all three cleanly at runtime in `v3.5`:

| Real Measured Join Time (`rp_bangclaw_bonus` DarkRP, 100% Models, 0 ERRORs) | Before (`v3.4`) | `v3.5 Hyper` (1st Join) | `v3.5 Hyper` (Cached Rejoin) |
| :--- | :---: | :---: | :---: |
| **Click Join → 1st 3D Frame (Total Spawn Time)** | `46.2s` *(34.2s rejoin)* | **`19.7s` (2.3x faster)** | **`14.5s` (3.2x faster!)** |
| **`Starting Lua...` + World Init Phase** | `18.0s` | **`9.9s`** | **`7.5s` (2.4x faster!)** |
| **Workshop Verify + Mount (12 Server GMAs)** | `~16–22s` | **`4.9s`** *(auto-caches paths)* | **`0 ms`** *(all 12/12 GMAs mounted locally, bypassed 4.5s Steam WebAPI!)* |
| **Local World (`gm_construct` Singleplayer)** | `~8–12s` | **`4.3s`** *(Client + Server Zero-JIT/GC burst)* | **`< 4s`** |

- **`GModDataPack::FindFile` O(N²) → O(1) Zero-Alloc Hash Lookup (`client.dll`):** stock GMod runs a linear `for (i = 0..3000) strcmp(table->GetString(i), path)` scan across **every single server Lua file** on every `include()` / `file.Exists()` call during `Starting Lua...` (20% of the entire map load!). `v3.5` replaces that 84-byte O(N) loop with a transparent O(1) `unordered_map` hash index — **3,000x faster lookups, zero allocations, 0% risk**.
- **`CTransitionTable::CreateTransitionOps` O(N²) Dedup Bypass (`shaderapidx9.dll`):** during map material loading, `shaderapidx9.dll` burns ~2 seconds doing byte-by-byte `memcmp` substring searches across 50,000+ state transitions just to save ~2 MB out of a 16.7 MB buffer. `v3.5` bypasses the redundant O(N²) scan with zero visual impact.
- **`CServerAddons` Instant 0ms Pre-Download + Local GMA Cache Bypass (`client.dll`):** stock GMod stalls for 4.5+ seconds waiting on Steam WebAPI (`SendQueryUGCRequest`) *before* even starting downloads, and then ticks only **1 cached addon per loading-screen frame**. `v3.5` kicks off parallel Steam downloads at **0 ms** (4.5s earlier!), drains cached addons in tight bursts (up to 128/frame), and caches verified `fileId → .gma` paths in `gmodturbo_ws_cache.bin` so subsequent joins mount **100% of server models locally in ~0–50 ms** without waiting on Steam WebAPI at all.
- **Zero-JIT + Zero-GC `Starting Lua...` Burst (Client + Local Server):** pauses both LuaJIT GC (`LUA_GCSTOP`) and JIT tracing (`LUAJIT_MODE_OFF`) during one-shot startup script compilation on **both** `CLIENT` (`stateType=0`) and local singleplayer/listen `SERVER` (`stateType=1`), then restores full JIT + BudgetGC automatically right after spawn.
- **3 Live Modes in `F11` (`FastJoin Mode`):** `NORMAL` (v3.4), **`HYPER`** *(default — maximum speed with 100% models & 0 ERRORs)*, and `ABSURD` *(adds `cl_downloadfilter mapsonly` speedrun mode with silent background Workshop downloads for maximum possible join speed)*.

---

## Performance & Benchmarks

![GModTurbo x64 v3.0 Benchmarks](assets/benchmark.svg)

| Workload (DarkRP 80–120 Players, CPU-Bound) | Stock GMod x64 | v3.0 `Quality` *(0% Visual Loss)* | v3.0 `MaxFPS` *(Competitive)* |
| :--- | :---: | :---: | :---: |
| **City Hub / Spawn (500–750 DrawCalls/f)** | 98 FPS | **126 FPS (+29%)** | **144 FPS (+47%)** |
| **Gunfight + Dense 3D2D HUD & Props** | 76 FPS | **98 FPS (+29%)** | **110 FPS (+45%)** |
| **1% Low FPS (Frame-Budgeted LuaJIT GC)** | 46 FPS | **64 FPS (+39%)** | **72 FPS (+57%)** |
| **Workshop Legacy LZMA Extract (500 MB)** | ~14.2s (1 thread) | **2.4s (12 threads — 5.9x faster)** | **2.4s (12 threads — 5.9x faster)** |

### Live In-Game `net_graph` Proof (`v3.2.0` — 2194 FPS)

![GModTurbo x64 v3.2 Live 2194 FPS](assets/fps_2194.png)

> Actual gains depend on server Lua optimization and CPU headroom; the largest improvements happen on heavily populated CPU-bound DarkRP servers where Source Engine stalls on DX9 draw calls, single-thread scheduling, and LuaJIT mcode/GC spikes.

---

## Architecture

![GModTurbo x64 v3.0 Architecture](assets/architecture.svg)

---

## What GModTurbo v3.5 Fixes Natively

| Bottleneck in Stock GMod x64 | Native Fix in GModTurbo v3.5 |
| :--- | :--- |
| **Brutally slow server & local world join (Connect → Spawn)** — `GModDataPack::FindFile` runs O(N²) `strcmp` across 3,000 Lua files on every `include()`, `shaderapidx9` runs O(N²) `memcmp` state-transition dedup, `CServerAddons` blocks 4.5s on Steam WebAPI & ticks 1 cached GMA per 60 FPS frame, `loading.lua` runs O(N²) `file.Exists`, `Starting Lua...` burns CPU on one-shot JIT traces & GC sweeps, and `mod_forcetouchdata 1` + `snd_async_minsize 262144` stall on models & sounds | **FastJoin Hyper Engine (`v3.5`)**: replaces `GModDataPack::FindFile` O(N²) loop with O(1) zero-alloc hash lookup, bypasses `shaderapidx9` O(N²) dedup, adds **0ms Workshop Pre-Download + Local GMA Cache (`0 ms` mount bypass)** + Burst-Drain Workshop (up to 128/frame), pauses JIT+GC during `Starting Lua...` on both **Client & Local Server**, uncaps loading tickrate (`fps_max_menu 0`, `fps_max_nofocus 0`, `mod_forcetouchdata 0`, `mod_touchalldata 0`, `snd_async_minsize 0`), kills `loading.lua` O(N²) storm & remote `sv_loadingurl`, with live **`NORMAL` / `HYPER` / `ABSURD`** selector in `F11` |
| **Painfully slow Server Browser** — servers trickle in 1-by-1 via 4,000 separate CEF JS IPC calls, AngularJS re-digests every 100ms, and Steam wastes 75% of its ping budget on 3,500 empty servers | **ServerBrowserTurbo (`v3.3`)**: injects Valve's `empty=1` populated-first filter into `SteamMatchMakingServers002`, runs a native non-blocking **Winsock2 UDP `A2S_INFO` pinger (~1,200 pps)** with persistent binary cache & Main Menu pre-warm, and batches up to **80 servers per single Chromium JS IPC call** with memoized `StripWeirdSymbols` (zero modified files!) |
| **Leaky BSP PVS on huge DarkRP city maps** — renders players & props behind solid buildings | **Conservative BSP Hi-Z Software Occlusion Culler (`v3.2`)**: reads `worldspawn` solid walls from the active `.bsp` via `VFileSystem022`, rasterizes a `160×90` perspective-exact `1/W` depth buffer once per frame, and culls fully occluded models in `C_BaseAnimating::DrawModel` with exact `WorldToScreenMatrix` view-pass guards (0% water/mirror artifacts) |
| **Expensive 144Hz skeletal `SetupBones` on distant entities** (25–40% of CPU frame time on 80–120 player DarkRP) | **Adaptive `SetupBones` Distance Cache (`v3.2`)**: RTTI-hooks `IClientRenderable::SetupBones` (`vt[16]`) across all 111 entity vtables; keeps full 100% rate `< 700u` & LocalPlayer/viewmodel, serves thread-safe cached bone matrices at 1/2 rate (`700–1500u`) and 1/4 rate (`> 1500u`) |
| **Full-rate RTT shadow redraws every frame in `Quality` preset** | **Smart Half-Rate RTT Shadow Cache (`v3.2`)**: hooks `CClientShadowMgr::ComputeShadowTextures` (`vt[27]`) to cut RTT shadow CPU/GPU cost by ~50% while keeping full `Quality` shadows intact |
| **Global MSVC heap lock contention in `tier0.dll`** | **Lock-Free 256MB TLS Slab Allocator (`v3.2`)**: hooks `tier0.dll` `g_pMemAlloc` (`IMemAlloc`) for all `<= 2048B` allocations with a 2-cycle dedicated-arena ownership check (100% safe fallback for pre-existing & large allocations) |
| **Redundant D3D9 resource, shader, state & constant bindings** (~150–250k calls/sec on DarkRP 3D2D/UI) | **Expanded L1 D3D9 Cache (`v3.2`) + DXVK 3.2 Vulkan**: filters redundant `SetTexture`, `SetVertexDeclaration`, `SetVertexShader`, `SetPixelShader`, `SetStreamSource`, `SetIndices`, `SetRenderState`, `SetSamplerState`, `SetTextureStageState`, `SetFVF`, `SetViewport`, `SetScissorRect`, and `SetVS/PSConstF/B` (100% ABA-safe per-frame invalidation + StateBlock coherent) |
| **No runtime toggle UI** | **Interactive In-Game Control Menu (`F11`)**: sleek native D3D9 obsidian-glass menu with keyboard (`↑/↓`, `Enter`, `←/→`) & mouse click support, separating **Live Instant Toggles** from **Boot-Only (`RESTART`) Patches**, auto-saving every change to `gmod_turbo.ini` |
| **Slow cold startup (EXE → Main Menu)** — 130 MB `libcef.dll`, game DLLs & VPKs load synchronously; `cl_forcepreload` stalls the main thread | **FastBoot Engine**: 6-thread parallel NVMe OS page-cache prewarmer (~175 MB overlapped with Vulkan init), keeps Chromium on P-cores until a server is joined, enables async model/mesh/anim/vcollide loading (`mod_load_*_async 1`, `filesystem_use_overlapped_io 1`, `datacachesize 256`, `cl_forcepreload 0`) |
| **Dual hardcoded `vstdlib.dll` ThreadPool caps** (`CThreadPool::Start` clamps to **3**, `CGlobalThreadPool::Start` caps at **4**) | Dual wildcard signature patch bypasses both the 3-thread clamp and 4-thread cap in memory — unlocking **6–12 real worker threads** on modern CPUs |
| **Hybrid CPU (P-core / E-core) mis-scheduling** & heavy in-game Chromium/DHTML menus | Auto-detects P-cores & E-cores via `GetLogicalProcessorInformationEx`; pins Main & Render threads to distinct physical P-cores, moves Chromium/DHTML subprocesses to E-cores (`BELOW_NORMAL`) **only while in-game**, sets `0.5ms` timer resolution |
| **Tiny LuaJIT 2.1 limits (`512 KB` mcode) & 50–250ms GC stutters** | Hooks `CLuaShared::Create`/`Close` → `CLuaInterface::Init` & `CLuaInterface::Cycle` (Main Thread): boosts `maxmcode` to **16 MB**, `maxtrace` to **8000**, and runs **Frame-Budgeted incremental GC (`≤ 0.35ms` on fast frames only)** with **zero `_G` footprint** |
| **Sequential 1-by-1 Workshop downloads & single-threaded LZMA extraction** | **WorkshopTurbo + Live Loading HUD**: RTTI-hooks `CServerAddons::Think`, queues all missing server addons in Steam UGC in FIFO order (keeping #1 pinned at top priority), pre-extracts legacy `*_legacy.bin` archives in **up to 12 parallel threads** via native C 7-Zip `LzmaDec`, and renders a sleek native D3D9 telemetry card right above GMod's loading box (live NET MB/s, ISP %, sparkline, unpack speed & per-thread LEDs) |
| **Slow `Downloaded X of 1399 Lua files`** — throttled `CNetChan` + 1,000+ synchronous main-thread NTFS/Defender `cache/lua` disk writes | **LuaCacheTurbo + NetworkTurbo**: maximizes `rate` / `net_splitpacket_maxrate` to `1 MB/s` & `net_maxfragments 24576`, hooks `CLuaDatapack::SetFileContents` to offload all `garrysmod/cache/lua/*.lua` writes to a **4-thread background I/O pool** (0ms main-thread disk freeze), and shows live `LUA X/Y` + `files/s` on the Loading HUD |

---

## Requirements

- Windows 10 / 11 (64-bit)
- Garry's Mod switched to the **`x86-64`** beta branch (`Steam → Properties → Betas → x86-64`)
- Vulkan 1.3 capable GPU for DXVK *(if Vulkan is unavailable, GModTurbo automatically falls back to native Windows D3D9 while keeping all CPU/LuaJIT/Workshop/Network patches active)*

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
   - `-Preset Quality | Balanced | MaxFPS` (default: `Quality` — 0% visual loss)
   - `-AddDefenderExclusion` *(run as Admin to exclude `garrysmod\cache\lua` & `cache\workshop` from Windows Defender for faster joins on 1,500+ Lua servers)*
3. Launch Garry's Mod in **64-bit** mode.

### Uninstall
```powershell
powershell -ExecutionPolicy Bypass -File uninstall.ps1
```
Or delete `d3d9.dll`, `d3d9_dxvk.dll`, `dxvk.conf`, and `gmod_turbo.ini` from `<GarrysMod>\bin\win64\`. Original game binaries and 32-bit `gmod.exe` are never modified.

---

## In-Game Controls, Presets & Verification

- **`F11`** — Open/close the **Interactive GModTurbo v3.2 Control Menu** (live ON/OFF toggles + boot-only patches clearly badged `RESTART`, keyboard `↑/↓` + `Enter` or mouse click, auto-saved to `gmod_turbo.ini`) and print full live telemetry to console.
- **`Shift + F11`** — Hot-reload `gmod_turbo.ini` and apply preset changes live without restarting Garry's Mod *(zero conflict with stock GMod F1–F10 binds or Steam F12)*.
- **`Ctrl + F11`** — Toggle/pin the native **Loading Telemetry HUD** card anytime *(auto-appears directly above GMod's Workshop & Lua loading dialog and fades out smoothly when done)*.
- **Optional Steam Launch Options for even faster boot:** `-novid -nojoy -nohltv -nosteamcontroller`
- **Telemetry log:** `<GarrysMod>\bin\win64\gmod_turbo.log` (auto-creates `gmod_turbo.ini` if missing).

| Preset | Visual Impact | What It Does |
| :--- | :---: | :--- |
| **`Quality`** *(default)* | **None (0%)** | Keeps all stock shadows, water reflections, facials, and decals; runs full DXVK + L1 State/Const Cache + ThreadPool + P/E-core + LuaJIT 16MB + Frame-Budgeted GC + WorkshopTurbo + NetworkTurbo |
| **`Balanced`** | Minimal | Adds `r_shadowrendertotexture 0`, `r_shadowmaxrendered 12`, `r_drawmodeldecals 0` while keeping water & facial animations |
| **`MaxFPS`** | Competitive | Full DarkRP competitive preset (disables RTT shadows, model decals, facial flexes/teeth/eyes, water reflections/refractions) |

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

Developed by **[@slpkbt](https://github.com/slpkbt)** (Full architecture, reverse engineering, native C++20 implementation & release automation).

## Third-Party Components & License

- **GModTurbo** — MIT License (see [LICENSE](LICENSE))
- [**DXVK**](https://github.com/doitsujin/dxvk) — zlib/libpng License
- [**7-Zip LZMA SDK**](https://github.com/ip7z/7zip) (`third_party/lzma/`) — Public Domain
