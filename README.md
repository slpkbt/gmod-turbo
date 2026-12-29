<p align="center">
  <img src="assets/gt.svg" width="128" alt="">
</p>

<h1 align="center">GMod Turbo</h1>

<p align="center">
  A Windows x64 client mod for Garry’s Mod.<br>
  Reduce frame time, track slow frames and see where loading time goes.
</p>

<p align="center">
  <a href="https://github.com/slpkbt/gmod-turbo/releases/latest"><img alt="Latest stable release" src="https://img.shields.io/github/v/release/slpkbt/gmod-turbo?label=stable&amp;color=237b69"></a>
  <a href="https://github.com/slpkbt/gmod-turbo/actions/workflows/ci.yml"><img alt="Windows build" src="https://github.com/slpkbt/gmod-turbo/actions/workflows/ci.yml/badge.svg?branch=main"></a>
  <a href="LICENSE"><img alt="MIT license" src="https://img.shields.io/badge/license-MIT-28688b"></a>
</p>

<p align="center">
  <strong><a href="https://github.com/slpkbt/gmod-turbo/releases/latest/download/GModTurbo-x64.zip">Download for Windows x64</a></strong> ·
  <a href="#install">Install</a> ·
  <a href="#performance">Benchmarks</a> ·
  <a href="#controls">Controls</a> ·
  <a href="#uninstall-and-rollback">Uninstall</a> ·
  <a href="release7/INSTALL.md">По-русски</a>
</p>

On one test PC, a scene with 384 frozen props ran at **137 FPS in Vanilla, 187 in 6.3.0 and 230 in the 7.0 Quality release candidate**. With 30 NPCs the difference between 6.3.0 and the candidate narrowed to 156 versus 163 FPS. [See the measured ranges](BENCHMARKS.md).

## Install

1. Close the game. Download the [release ZIP](https://github.com/slpkbt/gmod-turbo/releases/latest/download/GModTurbo-x64.zip) and [SHA-256 file](https://github.com/slpkbt/gmod-turbo/releases/latest/download/GModTurbo-x64.zip.sha256). Check the hash and extract the entire ZIP outside the game folder.
2. Open PowerShell in the extracted **GModTurbo-x64** directory and run `.\install.ps1`. If Steam has multiple libraries, pass the actual game location with `-GModPath`.
3. Start Garry’s Mod in 64-bit mode. Press **F11** to open the panel. Start with **Quality**.

```powershell
.\install.ps1 -GModPath 'D:\SteamLibrary\steamapps\common\GarrysMod'
```

Already using 6.x? Run the installer once with the game closed. Keep the installer and backups for rollback. The first installation backs up and replaces the existing proxy. If another mod owns `bin/win64/d3d9.dll`, resolve that conflict before installing.

![GMod Turbo running on gm_construct with the frame-time graph and Quality profile](assets/overview.png)

## What changed in 7.0

- **Quality** retains normal animation updates, shadows, sky passes, particles and game downloads. The renderer avoids redundant state changes and invalidates its cache when ownership or the device changes.
- **Loading** separates menu readiness, Lua startup and the first world frame. Repeat joins can reuse a local record of file reads.
- **F11** adds searchable settings, frame history, profile import and export, and English and Russian layouts.
- **The console** lets you search large logs, group repeats, filter Lua errors and export UTF-8 text.
- **Signed updates** can wait until you leave the game. Each managed upgrade keeps a rollback snapshot.

[Release notes](https://github.com/slpkbt/gmod-turbo/releases/tag/v7.0.0) · [Detailed changelog in Russian](release7/CHANGELOG.md)

## Performance

**Average FPS / 1% low / 0.1% low**, shown as medians across runs. Core i5-13600KF, RTX 5060, gm_construct at 1080p unless noted. Each fresh game process used warm caches, four seconds of warm-up and a nine-second measurement window. VSync and the frame cap were off.

These are **release candidate measurements** from a 126-launch comparison. The final package includes later changes to updates, FastDL cancellation, console shortcuts and rollback. Its smoke tests are [reported separately](release7/VERIFICATION.md).

![Average FPS and 1% low with ranges across runs](assets/benchmark.svg)

| Scene | Runs per version | Vanilla | 6.3.0 | 7.0 RC Quality |
|---|---:|---:|---:|---:|
| Empty Sandbox | 6 | 378/141/101 | 599/263/184 | 782/297/202 |
| 384 frozen props | 6 | 137/64/49 | 187/83/66 | 230/95/74 |
| 112 moving props | 6 | 191/89/75 | 286/117/90 | 313/127/91 |
| 30 NPCs | 2 | 112/57/44 | 156/80/63 | 163/84/64 |
| 256 Lua entities | 2 | 158/67/51 | 200/96/76 | 260/118/89 |
| Local DarkRP, empty | 3 | 414/244/177 | 617/301/226 | 817/354/238 |
| Empty Sandbox, 1440p | 6 | 409/146/94 | 576/272/192 | 804/311/203 |

The main table keeps locked sessions separate. Windows lock state was unrecorded for the earliest rounds. Of 126 runs, 105 were grouped for comparison, including the separate locked-session results. [The index](release7/results/index.csv) accounts for the other 21. Two-run samples are exploratory. These local scenes cannot predict FPS on a populated multiplayer server.

**Trade-offs.** The 7.0 candidate used more memory than Vanilla. In the two matching NPC rounds, map time rose from 2.10 to 2.31 s versus 6.3.0. In locked sessions, 0.1% lows fell on both the Lua and DarkRP workloads.

<details>
<summary><strong>Frame times, stalls, startup and memory</strong></summary>

Empty Sandbox at 1080p, median of six launches per version.

| Metric | Vanilla | 6.3.0 | 7.0 RC Quality |
|---|---:|---:|---:|
| Median frame, ms | 2.48 | 1.60 | 1.16 |
| p99 frame, ms | 5.67 | 3.06 | 2.72 |
| Slowest frame per run, ms | 12.71 | 6.42 | 6.81 |
| Frames over 16.67 ms | 0 | 0 | 0 |
| Frames over 100 ms | 0 | 0 | 0 |
| Process to menu DOM, s | 1.391 | 1.538 | 1.451 |
| Map request to first frame, s | 2.582 | 2.078 | 2.047 |
| Process to first world frame, s | 4.329 | 3.973 | 3.854 |
| Peak working set, MiB | 550 | 772 | 764 |

The median map time was 2.047 s versus 2.078 s in 6.3.0. Within rounds, the median change was +0.6%. The two summaries differ because the median of paired changes can differ from a comparison of column medians. An earlier 17% slowdown compared different graphics backends. [Backend investigation](release7/REGRESSIONS.md)

A local listen server loaded the map. A separate SRCDS test timed out even on Vanilla. There is no dedicated-server connection or reconnect speed claim. [Game and installation checks](release7/VERIFICATION.md)

</details>

<details>
<summary><strong>Console timing, stability and update checks</strong></summary>

The console test sent 10,000 distinct messages to an earlier development console and the virtualized implementation. Building and showing the visible log fell from 3,527 ms to 10.52 ms. Enqueueing the same batch including the window update rose from 0.89 ms to 1.97 ms. This comparison covers the separate console benchmark. The public 6.3.0 build did not include that development console.

The final package completed five signed upgrades from a test prerelease in the real Windows client. The old DLL remained mapped until exit. The next launch loaded 7.0.0, confirmed rendering and kept the test settings and profiles. Separate tests covered cancellation, deferral, skipping, interrupted writes, rollback and a locked file. [Verification record](release7/VERIFICATION.md).

</details>

### Method

Each launch used the same map, camera, settings and workload within its comparison group. The harness rotated the order of Vanilla, 6.3.0 and 7.0.0. It timed unique client `PostRender` callbacks with `SysTime`. FPS is the frame count divided by elapsed time. The lows use the mean of the slowest 1% or 0.1% of frame intervals. These are engine measurements. They do not measure monitor output or input latency.

[Full results, methodology and regressions](BENCHMARKS.md) · [Per-run comparisons](release7/results/pairs.csv) · [Frame intervals](release7/results/runs.jsonl.gz)

## Interface

| Graphics settings | Console |
|:---:|:---:|
| [![Graphics](assets/graphics.png)](assets/graphics.png) | [![Console with a sample log](release7/ui/console-en.png)](release7/ui/console-en.png) |

The console screenshot uses a test log. [Russian interface](assets/overview-ru.png) · [Update screen from the local test release](assets/update.png) · [Design and layout tests](release7/UI.md)

## Profiles

| Profile | What to expect |
|---|---|
| **Quality** | Default. Keeps the normal scene and content. Start here when comparing with the unmodified game. |
| **Balanced** | Reduces some shadow and decal work. Scene details can change. |
| **Performance** | Allows more visible changes to effects, faces and water. The legacy MaxFPS name maps here. |
| **Custom** | Choose individual options and inspect their dependencies. |

Some changes take effect after a restart. The panel identifies them. Switching back to Quality restores supported settings that Turbo still controls in the same process. It cannot infer what every archived setting was before an older installation.

## Controls

| Shortcut | Action |
|---|---|
| **F11** | Open or close settings |
| **Ctrl + F** / **Ctrl + L** | Search settings / switch language with the panel open |
| **Shift + F11** | Reload `gmod_turbo.ini` |
| **Ctrl + F11** | Pin or unpin the loading display |
| **Alt + F11** | Record a ten-second diagnostic profile |
| **Key below Esc** | Toggle the Turbo console |
| **Ctrl + key below Esc** | Use the built-in game console |

For mouse control, open the pause menu before F11. The key below Esc toggles the console even on a Russian layout. Paste the letter **ё** when needed.

Inside the console, **Ctrl + F** searches, **Ctrl + G** groups adjacent repeats and **Ctrl + S** exports the log. Review exports before sharing. [Console shortcuts and tests](release7/CONSOLE.md)

## Automatic updates

Open **F11 → Updates** to check manually, disable automatic checks or opt into prereleases. Stable is the default. An automatic check uses a six-hour cache. You can skip a version or defer its reminder for a day.

**Update now** downloads the package after verifying the signed manifest. The updater checks the ZIP and prepares a backup. Choose whether to restart through Steam, install after exit or cancel. Files are replaced only after the game exits. The new version checks its files and rendering startup before confirming the update. [Recovery and signing details](release7/UPDATES.md)

## Compatibility and limitations

- Windows x64 and the 64-bit Garry’s Mod client. Tested on the public build **27128702**. The updater uses .NET Framework 4.8.
- DXVK 3.2 is bundled. For native Direct3D 9, set `UseDXVK=0` in the Render section and restart. The first use of a graphics driver or shader cache can cause additional stalls.
- The proxy shares a filename with some overlays and graphics mods. Do not stack two proxies under the same name.
- Engine updates can change native interfaces. A passing test on this build does not guarantee compatibility with other branches, add-ons or server rules. This is a client installation. Leave dedicated server files alone.

<details>
<summary><strong>Technical notes</strong></summary>

Turbo keeps rendering calls on the engine’s own path. It caches repeated D3D9 state and text measurements, prepares bounded file reads, moves percentile calculations off the render thread and avoids permanent Lua profiling hooks. Optional scene optimizations have separate settings. The more aggressive visibility and animation shortcuts stay off in Quality.

[Architecture](release7/ARCHITECTURE.md) · [Rendering](release7/RENDER.md) · [CPU scheduling](release7/CPU.md) · [Loading](release7/LOADING.md) · [Tested ideas](release7/RESEARCH.md)

</details>

## FAQ

**Why does my frame counter disagree with the table?** The panel samples Present calls. The benchmark uses an identical Lua measurement in all three builds. A frame cap, other players, a different map, background apps and Workshop content can all change the result.

**Where are my settings?** Open `bin/win64/gmod_turbo.ini` under Garry’s Mod. A managed upgrade keeps this file and your DXVK configuration. Use the panel to export a profile before testing another setup.

**What if F11 does nothing?** Check that the game is running the x64 client, inspect `bin/win64/gmod_turbo.log`, and verify `EnableHotkeys=1`. If the game fails to start, close it and use the rollback script.

## Uninstall and rollback

Close the game. In the directory that contains the extracted scripts, run **one** of the following. Add the same `-GModPath` used for installation if required.

| Command | Result |
|---|---|
| `.\uninstall.ps1 -Rollback` | Undo the most recent managed installation or recover an interrupted replacement |
| `.\uninstall.ps1` | Restore the files present before the first managed 7.x installation |

If you upgraded from 6.x, a full restore can bring that version back. Keep `bin/win64/_gmod_turbo_v7` until you no longer need the snapshots.

## Build from source

Use Windows x64, PowerShell 7.7, Zig 0.17.1 and .NET Framework 4.8. Run these commands from the repository root.

```powershell
.\build.ps1
.\tests\packaging.ps1
```

The ZIP, SHA-256 checksum, manifest and unpacked files appear in `dist`. The first build fetches and verifies DXVK. Use `-Offline` with a populated cache. Local builds do not include a release signature unless explicitly signed. [Build details](release7/PACKAGING.md) · [Signing](release7/SIGNING.md)

## License

GMod Turbo uses the [MIT license](LICENSE). Bundled dependencies retain their own licenses. See the `licenses` directory in the release archive.

## How this project was built

All GMod Turbo code in this repository was written by two advanced AI models, **GPT-6.3 Astra** and **Gemini 4 Neon**, under human supervision. The project author defined the tasks, wrote the prompts, gave commands and instructions, and reviewed the results. The models carried out all programming work.
