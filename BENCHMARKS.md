# GMod Turbo 7.0.0 benchmarks

On this PC, the Quality release candidate averaged **230 FPS with 384 frozen crates**, up from 187 in 6.3.0 and 137 in Vanilla (medians). With 112 moving crates the corresponding results were 313, 286 and 191 FPS. The improvement over 6.3.0 varied with the workload. The slowest physics frame also got longer.

> **Build scope.** The 126 launches used a 7.0.0 Quality candidate (DLL SHA-256 starting `61d93b3b`) that predates the updater and final FastDL, Ctrl+S and rollback changes. The published binary has no equivalent timing series. No other 7.0 profiles were measured in these rounds. See [release checks](release7/VERIFICATION.md) for the separate functional tests.

[All metrics and ranges](release7/results/SCENES.md) · [Summary CSV](release7/results/scenes.csv) · [Individual pairs](release7/results/pairs.csv) · [Run index](release7/results/index.csv)

## Average FPS

Each column shows the median of the per-run averages, followed by the minimum and maximum. The last two columns compare the RC to each baseline **within the same round** before taking the median percentage. Dividing the displayed medians can give a different answer.

| Scene | Rounds | Vanilla | 6.3.0 | 7.0 Quality RC | vs Vanilla | vs 6.3.0 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Empty 1080p | 6 | 378.1 (330.3–471.2) | 599.3 (372.2–630.9) | 782.5 (592.2–885.5) | +98.4% | +31.1% |
| Empty 1440p | 6 | 409.3 (343.8–437.9) | 575.8 (374.7–638.9) | 804.4 (581.9–926.2) | +96.5% | +39.3% |
| Frozen props | 6 | 137.2 (125.9–151.3) | 187.2 (178.9–222.7) | 230.0 (204.7–239.3) | +67.8% | +23.6% |
| Physics | 6 | 190.6 (179.1–197.2) | 285.9 (240.8–307.9) | 313.2 (294.8–364.4) | +71.8% | +8.2% |
| NPCs | 2 | 112.0 (111.8–112.1) | 156.1 (156.1–156.1) | 162.9 (158.5–167.3) | +45.5% | +4.3% |
| Lua entities | 2 | 157.9 (156.4–159.5) | 200.4 (196.5–204.3) | 260.4 (233.1–287.8) | +65.1% | +30.3% |
| DarkRP | 3 | 414.1 (394.3–455.1) | 616.7 (583.9–617.7) | 816.7 (730.8–849.5) | +86.7% | +32.2% |

- **Empty Sandbox** measures a fixed view of `gm_construct`. The two resolutions were separate series with different session records. Their difference cannot isolate the cost of resolution.
- **Loaded Sandbox** adds 384 frozen crates, 112 crates pushed upwards every 0.8 s, 30 citizens or 256 Lua `base_anim` entities, one workload at a time. Frozen props ranged from **−6.6% to +30.9%** against 6.3.0, with five wins in six rounds. Physics ranged from **+2.8% to +47.9%**.
- **DarkRP** uses the same fixed camera on a local listen server with a single player. A populated server adds networking, player models, server scripts and Workshop content. These numbers cannot predict its frame rate.

## Frame pacing

All slash-separated values follow **Vanilla / 6.3.0 / 7.0 Quality RC**. Higher lows and shorter frame times are better. These are medians across runs.

| Scene | 1% low, FPS | 0.1% low, FPS | p50, ms | p99, ms |
| --- | ---: | ---: | ---: | ---: |
| Empty 1080p | 141.0 / 262.6 / 297.3 | 100.7 / 184.0 / 202.4 | 2.48 / 1.60 / 1.16 | 5.67 / 3.06 / 2.72 |
| Empty 1440p | 146.4 / 271.7 / 311.0 | 94.0 / 191.8 / 203.1 | 2.29 / 1.66 / 1.13 | 4.98 / 3.13 / 2.64 |
| Frozen props | 64.3 / 82.9 / 95.4 | 49.3 / 66.3 / 73.6 | 6.89 / 5.08 / 4.15 | 13.55 / 10.69 / 8.69 |
| Physics | 89.1 / 117.5 / 126.8 | 74.7 / 90.4 / 90.7 | 4.91 / 3.13 / 2.79 | 9.59 / 7.21 / 6.66 |
| NPCs | 57.2 / 80.4 / 84.2 | 43.9 / 63.3 / 64.1 | 8.68 / 6.17 / 5.95 | 13.60 / 10.30 / 10.33 |
| Lua entities | 66.7 / 95.9 / 118.0 | 50.8 / 76.5 / 88.7 | 6.04 / 4.78 / 3.70 | 11.78 / 9.05 / 6.97 |
| DarkRP | 244.0 / 301.4 / 353.6 | 177.3 / 226.0 / 238.5 | 2.28 / 1.53 / 1.11 | 3.66 / 2.85 / 2.29 |

The QHD 0.1% low rose by the column medians but **fell 2.0%** by paired change against 6.3.0. NPC p99 rose 0.3%. The slowest 0.1% can comprise just two frames in a nine-second run, so single spikes carry considerable weight.

### Hitches and stalls

Counts are totals across the measured windows in each row. The thresholds overlap. Longest intervals are absolute maxima across all rounds, with warm-up reported separately.

| Scene | >16.67 ms | >33.33 ms | Longest, ms | Longest warm-up, ms |
| --- | ---: | ---: | ---: | ---: |
| Empty 1080p | 1 / 0 / 0 | 0 / 0 / 0 | 18.56 / 15.15 / 15.70 | 11.33 / 8.79 / 14.64 |
| Empty 1440p | 2 / 0 / 0 | 0 / 0 / 0 | 18.71 / 9.33 / 10.02 | 19.32 / 11.13 / 10.90 |
| Frozen props | 52 / 2 / 4 | 5 / 0 / 0 | 42.94 / 17.92 / 18.49 | 24.97 / 27.24 / 25.17 |
| Physics | 6 / 0 / 1 | 0 / 0 / 0 | 19.87 / 13.08 / 22.88 | 17.26 / 16.44 / 14.00 |
| NPCs | 11 / 2 / 1 | 0 / 0 / 0 | 28.46 / 17.83 / 19.40 | 25.97 / 13.62 / 18.49 |
| Lua entities | 8 / 0 / 0 | 0 / 0 / 0 | 22.88 / 14.16 / 13.67 | 21.92 / 12.55 / 16.95 |
| DarkRP | 0 / 0 / 0 | 0 / 0 / 0 | 6.76 / 6.68 / 8.09 | 7.89 / 19.90 / 12.70 |

In the main comparison no interval exceeded 50, 100 or 250 ms during sampling or warm-up. Against 6.3.0 the RC had four intervals above 16.67 ms instead of two with frozen props. In physics the maximum rose from 13.08 to 22.88 ms. These short samples cannot establish the frequency of rare freezes during extended play or map loading.

## Startup and local map loading

Times are seconds, lower is better. The menu marker records a callback from the HTML menu. The world marker is the first `PostRender` with a valid player. Neither establishes when a human can interact. Process times include marker polling. Map times use the in-game clock from request to first render. Medians for separate stages do not add up to the median total.

| Scene | Process → menu DOM | Request → world | Process → world | Map vs 6.3.0 |
| --- | ---: | ---: | ---: | ---: |
| Empty 1080p | 1.391 / 1.538 / 1.451 | 2.582 / 2.078 / 2.047 | 4.329 / 3.973 / 3.854 | +0.6% |
| Empty 1440p | 1.433 / 1.455 / 1.438 | 2.972 / 2.199 / 2.089 | 4.795 / 4.021 / 3.884 | -2.8% |
| Frozen props | 1.515 / 1.552 / 1.574 | 2.870 / 2.330 / 2.242 | 4.785 / 4.305 / 4.150 | -2.7% |
| Physics | 1.467 / 1.544 / 1.482 | 3.107 / 2.141 / 2.173 | 4.937 / 4.027 / 4.082 | -3.7% |
| NPCs | 1.448 / 1.500 / 1.492 | 3.056 / 2.098 / 2.309 | 4.861 / 3.988 / 4.200 | +10.1% |
| Lua entities | 1.553 / 1.624 / 1.601 | 2.918 / 2.448 / 2.308 | 4.814 / 4.432 / 4.287 | -3.7% |
| DarkRP | 1.393 / 1.476 / 1.391 | 3.946 / 2.829 / 2.771 | 5.709 / 4.593 / 4.541 | -2.1% |

The empty 1080p map loaded in 1.826–2.206 s on the RC. Its paired change against 6.3.0 ranged from −17.3% to +4.9%. Both NPC rounds were slower (+7.8% and +12.4%). Two rounds provide little evidence about repeatability.

An earlier **17.3% slowdown** compared native D3D9 on 7.0 with DXVK on 6.3.0. A separate six-round test with both on native D3D9 found a paired median of +16 ms, ranging from −138 to +165 ms. See the [loading investigation](release7/REGRESSIONS.md) and [66 diagnostic starts](release7/diagnostics/loading.csv). Those runs are outside this series.

**Server connection and reconnection remain unmeasured.** The separate SRCDS test timed out with Vanilla as well. A local map request provides no estimate of network connection time. [Verification notes](release7/VERIFICATION.md) cover repeat map tests separately.

## Memory

The working set measures resident process memory. Private bytes measure private committed memory, which can include nonresident pages. Each cell shows the median process peak in MiB. The harness sampled private bytes periodically and may miss brief peaks.

| Scene | Peak working set, MiB | Peak private bytes, MiB |
| --- | ---: | ---: |
| Empty 1080p | 550 / 772 / 764 | 986 / 1337 / 1331 |
| Empty 1440p | 649 / 962 / 954 | 1201 / 1686 / 1680 |
| Frozen props | 553 / 773 / 767 | 997 / 1344 / 1342 |
| Physics | 550 / 772 / 770 | 990 / 1342 / 1341 |
| NPCs | 568 / 778 / 774 | 1025 / 1363 / 1361 |
| Lua entities | 556 / 776 / 770 | 991 / 1342 / 1339 |
| DarkRP | 620 / 821 / 813 | 1128 / 1383 / 1380 |

Both Turbo versions used more resident memory than Vanilla. At 1080p in empty Sandbox, the RC used about 214 MiB more than Vanilla and 8 MiB less than 6.3.0. This comparison includes the graphics backend. It does not measure VRAM or long-term memory growth.

## Console

Separate Win32 tests compared the pre-redesign code at `907f4c0` with the redesigned console. These are five warm-series medians with 10,000 distinct synthetic lines on a hidden desktop. The test includes a real RichEdit window.

| Operation | Before, ms | Redesigned, ms |
| --- | ---: | ---: |
| Queue messages and force a window update | 0.89 | 1.97 |
| Build and display the log | 3526.71 | 10.52 |
| Search the log | 318.47 | 4.42 |
| Clear the search | 3371.70 | 4.31 |

Paging reduced display and search time. Queueing plus a forced repaint took longer. A second series measured 0.96 vs 0.99 ms for that step and 2638.56 vs 7.23 ms for display. See the [console protocol and stress tests](release7/CONSOLE.md). These timings measure UI work independently of gameplay.

## Test conditions and exclusions

- **System** — Windows x64, Intel Core i5-13600KF, NVIDIA GeForce RTX 5060, Garry’s Mod public build 27128702. Windowed 1920×1080 except QHD at 2560×1440. FPS uncapped, VSync off, `mat_antialias 0`, `mat_picmip 0`, `r_lod -1`. Sound, ordinary addons and Workshop disabled.
- **Configurations** — Vanilla used native D3D9. Both Turbo packages used DXVK. The recorded `mat_queue_mode` values were −1 / −1 / 2 and `gmod_mcore_test` values were 0 / 1 / 1. The harness disabled startup prewarming, browser acceleration, hotkeys and fast quit where available. Results include these configuration differences.
- **Sampling** — Each run used a fresh process with warm caches, 4 s of warm-up and 9 s of measurement. Cache state was assumed from the protocol. There was no post-reboot series. The [client script](tests/lab_client.lua) times successive unique rendered frames using `SysTime`. It cannot observe monitor presentation or input latency.
- **Calculation** — Average FPS equals 1000 divided by the mean interval in milliseconds. Each low uses the same formula over the slowest 1% or 0.1% of intervals, rounding the count up. Frame time p50 is the median and p99 uses nearest rank. The [calculator](tests/summarize_lab.py) keeps every interval in each accepted window.

All **126 processes** recorded completion and exited with code zero without a harness timeout. Each of seven scenes had six rounds of three variants in varying order. Windows session state affected timing, so the [index](release7/results/index.csv) preserves the original round assignments and exclusions.

| Windows session | Original rounds | Launches |
| --- | --- | ---: |
| Unrecorded | Empty 1080p, frozen props and physics 1–6, NPCs 1–2 | 60 |
| Unlocked | QHD 1–6, Lua 2–3, DarkRP 4–6 | 33 |
| Locked, separate below | Lua 5–6, DarkRP 1–2 | 12 |
| Excluded, changed or inconsistent within a round | NPCs 3–6, Lua 1 and 4, DarkRP 3 | 21 |

Unrecorded sessions remain uncertain. The main tables keep them in separate scenes from confirmed unlocked runs. All three variants were excluded together when session records disagreed. Groups with two or three rounds are exploratory.

<details>
<summary>Locked desktop results, for diagnostics only</summary>

These intervals describe engine callbacks while the desktop was locked. They cannot establish visible FPS. Both groups showed lower paired 0.1% lows than 6.3.0 (Lua −12.2%, DarkRP −15.8%).

| Scene | Rounds | Vanilla | 6.3.0 | 7.0 Quality RC | vs Vanilla | vs 6.3.0 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Lua, locked | 2 | 236.5 (232.5–240.6) | 330.1 (328.4–331.9) | 402.3 (395.0–409.5) | +70.2% | +21.8% |
| DarkRP, locked | 2 | 477.1 (469.0–485.2) | 613.6 (611.3–615.9) | 829.7 (828.1–831.2) | +74.0% | +35.2% |

| Scene | 1% low, FPS | 0.1% low, FPS | p50, ms | p99, ms |
| --- | ---: | ---: | ---: | ---: |
| Lua, locked | 154.8 / 201.2 / 225.1 | 132.5 / 155.1 / 134.6 | 4.13 / 2.98 / 2.37 | 5.88 / 4.47 / 3.68 |
| DarkRP, locked | 260.6 / 369.7 / 379.0 | 170.6 / 312.1 / 261.4 | 2.02 / 1.57 / 1.10 | 3.19 / 2.49 / 2.14 |

</details>

## Stability and updates

The launch series checks startup, one local map, a short render window and normal exit. Long multiplayer sessions and automatic updates are outside its scope.
A separate [updater test](tests/update_game.py) used a local release feed. All **five cycles** from 7.0.0-rc.1 to 7.0.0 verified the signed manifest and package, waited for game exit, installed the target DLL and confirmed startup on the next launch. The harness checked settings and profile hashes. Cancel, defer and skip were exercised separately. These tests cover a local feed and a harness-driven relaunch. See [release verification](release7/VERIFICATION.md) for installation, update and rollback evidence.

## Recalculate the results

Download the [105 accepted runs](release7/results/runs.jsonl.gz) or use the repository checkout. The [21 excluded runs](release7/results/excluded.jsonl.gz) are archived separately. From the repository root with Python 3.12, run the following in a fresh output directory.

```powershell
python -B tests/export_bench.py release7/results/runs.jsonl.gz dist/recalculated
```

Compare the generated `scenes.csv`, `pairs.csv` and `SCENES.md` with the [published tables](release7/results/). The [full method](release7/METHOD.md) describes controls, markers and reruns.
