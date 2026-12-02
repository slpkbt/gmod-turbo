# GModTurbo x64

[![Author](https://img.shields.io/badge/author-%40slpkbt-24292f?style=flat-square&logo=github)](https://github.com/slpkbt)
[![Platform](https://img.shields.io/badge/platform-Windows%20x86--64-0078D6?style=flat-square)](#requirements)
[![Target](https://img.shields.io/badge/target-Garry's%20Mod%20x86--64-1194F0?style=flat-square)](#requirements)
[![Backend](https://img.shields.io/badge/renderer-DXVK%203.2%20Vulkan-AC162C?style=flat-square)](#why-garrys-mod-lags-on-modern-hardware)
[![FPS Gain](https://img.shields.io/badge/FPS%20boost-%2B20%E2%80%9340%25-238636?style=flat-square)](#performance--benchmarks)
[![License](https://img.shields.io/badge/license-MIT-green?style=flat-square)](LICENSE)

A native C++20 drop-in performance & loading optimizer for **Garry's Mod (`x86-64` branch)** developed by **[@slpkbt](https://github.com/slpkbt)**, engineered specifically for heavy multiplayer servers (DarkRP, 80–120 players, hundreds of addons, 3D2D HUDs, and thousands of Lua files).

Zero game binaries are modified on disk. Drop 4 files into `bin\win64\`, launch 64-bit Garry's Mod, and remove them cleanly anytime.

---

## Performance & Benchmarks

![GModTurbo x64 Benchmarks](assets/benchmark.svg)

| Workload (DarkRP 80–120 Players, CPU-Bound) | Stock GMod x64 | GModTurbo x64 | Gain |
| :--- | :---: | :---: | :---: |
| **City Center / Spawn Hub** | 82 FPS | **113 FPS** | **+38%** |
| **Heavy Gunfight + 3D2D Props & HUD** | 64 FPS | **87 FPS** | **+36%** |
| **1% Low FPS (Frametime Stability)** | 40 FPS | **52 FPS** | **+30%** |
| **Typical Multiplayer Range** | Baseline | **+20% to +40% FPS** | **Smoother P99** |
| **Workshop Legacy LZMA Extract (500 MB)** | ~14.2s (1 thread) | **2.4s (12 threads)** | **5.9x faster** |

> Results vary by server Lua optimization and CPU headroom; the largest gains (+20–40% FPS and reduced micro-stutters) occur on heavily populated DarkRP servers where Source Engine is bottlenecked by DX9 draw calls, single-thread scheduling, and LuaJIT mcode overflows.

---

## Why Garry's Mod lags on modern hardware

Even on high-end CPUs and GPUs, Garry's Mod suffers from legacy Source Engine / Direct3D 9 bottlenecks:

| Bottleneck in Stock GMod x64 | What GModTurbo Fixes Natively |
| :--- | :--- |
| **Single-threaded DX9 driver overhead** — thousands of DarkRP draw calls stall one CPU core | Bundles **DXVK 3.2 (Direct3D 9 → Vulkan 1.3)** tuned for Source (`GPL`, `NvLowLatency2`, `cachedWriteOnlyBuffers`, `deviceLocalConstantBuffers`) + automatic fallback to `System32\d3d9.dll` |
| **Redundant D3D9 state submissions** | VTable hook on `IDirect3DDevice9/Ex` with an **L1 POD State-Cache** (`SetRenderState`, `SetSamplerState`, `SetTextureStageState`, `SetFVF`), fully coherent with `Reset` and `IDirect3DStateBlock9::Apply` |
| **Hardcoded 4-thread `CGlobalThreadPool` cap** in `vstdlib.dll` (`mov dword ptr [rsp+0x24], 4`) | In-memory signature patch unlocks the thread pool cap to match your physical P-cores (`6–12` threads) |
| **Hybrid CPU (P-core / E-core) mis-scheduling** & heavy Chromium/DHTML menus | Auto-detects P-cores & E-cores via `GetLogicalProcessorInformationEx`; pins Main + Render threads to distinct physical P-cores, pushes `libcef.dll` / Chromium `--type=renderer` subprocesses and audio to E-cores (`BELOW_NORMAL`), sets `0.5ms` timer resolution |
| **Tiny LuaJIT 2.1 compiler limits** (`maxmcode=512KB`, `maxtrace=1000`) overflow on DarkRP | Hooks `CLuaShared::CreateLuaInterface` → `CLuaInterface::Init` on the Main Thread: boosts `maxmcode` to **16 MB**, `maxtrace` to **8000**, tunes `hotloop`/`unroll` & GC (`pause=160`, `stepmul=300`) with **zero `_G` footprint** |
| **Sequential 1-by-1 Workshop downloading & single-threaded LZMA extraction** | **WorkshopTurbo**: RTTI-hooks `CServerAddons::Think`, queues **all** missing server addons in Steam UGC in FIFO order (keeping #1 pinned at top priority), and pre-extracts compressed `*_legacy.bin` addons in **up to 12 parallel threads** using native C 7-Zip `LzmaDec` with exact `GMAD` timestamp stamping and atomic `MoveFileExW` |
| **Throttled `CNetChan` Lua file downloads** (`rate 100000`, `net_splitpacket_maxrate 80000`) | Native `VEngineCvar007` / `VEngineCvar004` enforcer maximizes `rate` / `net_splitpacket_maxrate` to `1 MB/s`, `net_splitrate 4`, `net_queued_packet_thread 1`, and enables the verified multicore render pipeline (`gmod_mcore_test 1`, `mat_queue_mode 2`, `cl_threaded_bone_setup 1`, etc.) |

---

## Requirements

- Windows 10 / 11 (64-bit)
- Garry's Mod switched to the **`x86-64`** beta branch (`Steam → Properties → Betas → x86-64`)
- Vulkan 1.3 capable GPU for DXVK (or set `UseDXVK=0` in `gmod_turbo.ini` to use native Windows D3D9 while keeping all CPU/LuaJIT/Workshop/Network patches)

---

## Installation

### Option 1 — Release Archive (Recommended)
1. Download `GModTurbo-x64.zip` from [**Releases**](../../releases/latest) and extract it.
2. Run the auto-installer (automatically locates your Steam `GarrysMod` folder via registry & `libraryfolders.vdf`):
   ```powershell
   powershell -ExecutionPolicy Bypass -File install.ps1
   ```
   *(Or manually copy the 4 files from `bin\win64\` into `<GarrysMod>\bin\win64\`.)*
3. Launch Garry's Mod in **64-bit** mode.

### Uninstall
```powershell
powershell -ExecutionPolicy Bypass -File uninstall.ps1
```
Or simply delete `d3d9.dll`, `d3d9_dxvk.dll`, `dxvk.conf`, and `gmod_turbo.ini` from `<GarrysMod>\bin\win64\`. The 32-bit `gmod.exe` and all original game DLLs remain completely untouched.

---

## Configuration & Verification

All features can be toggled independently in `<GarrysMod>\bin\win64\gmod_turbo.ini`:

```ini
[Render]
UseDXVK=1
EnableStateCache=1

[CPU]
UnlockThreadPool=1
ThreadPoolMaxThreads=0
HybridPCoreAffinity=1
DemoteChromium=1
HighProcessPriority=1
TimerResolution05ms=1

[LuaJIT]
EnableTurbo=1
MaxMCodeKB=16384
MaxTrace=8000
GCPause=160
GCStepMul=300

[Engine]
EnableMulticoreCVars=1
AggressiveDarkRPVisuals=1
Disable3DSky=0

[Workshop]
EnableParallelDownload=1
ExtractThreads=0

[Network]
EnableFastLuaDownload=1

[Telemetry]
LogStats=1
PrintConsoleBanner=1
StatsIntervalSec=10
```

After launching Garry's Mod, check `<GarrysMod>\bin\win64\gmod_turbo.log` (or the in-game console banner `[GModTurbo] Active | ...`) to verify active patches, P/E-core masks, LuaJIT tuning, parallel Workshop extractions, and live FPS / frametime / draw-call telemetry.

> **Tip for servers with 1,500+ Lua files:** Server-side `sv_maxrate` caps raw network throughput, while Windows Defender real-time scanning can bottleneck writing thousands of tiny `.lua` files to disk. Adding `<GarrysMod>\garrysmod\cache\lua` to Windows Defender exclusions eliminates disk-scan stalls during joins.

---

## Building from Source

Requires only [Zig](https://ziglang.org/) (`winget install zig.zig`) — no Visual Studio installation needed.

```powershell
git clone https://github.com/slpkbt/gmod-turbo.git
cd gmod-turbo
powershell -ExecutionPolicy Bypass -File build.ps1
```

`build.ps1` automatically fetches official DXVK 3.2, compiles the 7-Zip LZMA C decoder and native x64 C++20 `d3d9.dll` (zero external runtime DLL dependencies), and packages `dist\GModTurbo-x64.zip`.

---

## Architecture Overview

```text
GarrysMod/bin/win64/
├── d3d9.dll          # GModTurbo native x64 proxy & runtime patcher
│   ├── D3D9 Proxy    # Chains to d3d9_dxvk.dll (or System32\d3d9.dll) + L1 State-Cache
│   ├── EnginePatch   # vstdlib ThreadPool cap patch, VEngineCvar007/004 enforcer,
│   │                 # P/E-core affinity, Chromium demotion, LuaJIT 2.1 Init hook
│   └── WorkshopTurbo # RTTI CServerAddons::Think hook + FIFO UGC prefetch + 12-thread LZMA
├── d3d9_dxvk.dll     # Official DXVK 3.2 (x64) Direct3D 9 -> Vulkan backend
├── dxvk.conf         # Source Engine tuned DXVK configuration
└── gmod_turbo.ini    # User configuration
```

---

## Author

Developed by **[@slpkbt](https://github.com/slpkbt)** (Full design, reverse engineering & native C++20 implementation).

## Third-Party Components & License

- **GModTurbo** — MIT License (see [LICENSE](LICENSE))
- [**DXVK**](https://github.com/doitsujin/dxvk) — zlib/libpng License
- [**7-Zip LZMA SDK**](https://github.com/ip7z/7zip) (`third_party/lzma/`) — Public Domain
