# Performance challenge

These are ten costs isolated during development. They have different units and workload sizes. Ordering them by elapsed time across fixtures would make a synthetic 65,536-call batch look like a single frame. The [release comparison](../BENCHMARKS.md) is the place to assess the combined effect.

| Work | Evidence from development | Change, control and limits |
|---|---|---|
| Show a 10,000-line log | 3,527 → 10.52 ms | Virtualize the visible range and store text once. [Console](CONSOLE.md) measures the increase in enqueue time separately. The baseline was an unreleased console. |
| Check 256 FastDL folders | 101.1 → 6.63 ms | Check the destination before building parent paths. Repeat creation and missing-parent cases cover both paths. No bandwidth change. |
| Plan reads for 512 missing files | 53.66 → 8.69 ms | Reuse parent lookups within one prefetch plan. Later passes rescan. |
| Record 65,536 repeat paths | 28.63 → 5.58 ms | Normalize on the stack and check duplicates. Verify full-history handling and reset after saving. |
| Build Lua keys for 16 MiB | 13.59 → 0.78 ms | Index candidates cheaply, then compare complete compressed bytes before using the result. Test forced collisions and stale generations. This time excludes decompression. |
| Parse a 65,536-entry VPK tree | 5.68 → 0.41 ms | Group extension and directory checks. Validate lengths even on skipped entries. Truncated fixtures fail cleanly. |
| Recheck 65,536 absent menu materials | 4.57 → 2.53 ms | Validate extensions on insertion. The first exact-key design cost about 7.7 ms and was revised. Test mount, expiry and concurrent access. |
| Plan 256 large GMA files | 1.04 → 0.25 ms | Parse each directory once, then use a bounded stable selection. Compare with a full sort on 500 generated plans. |
| Project and rasterize visibility data | 101.90 → 41.90 µs serial p50 | Batch four triangles and check depth and mip bytes. The adaptive pool handles larger tasks. Forced parallelism lost on paced light work. This path is disabled in Quality. |
| Delay from entity creation to the first rendered frame | 263 vs 75 ms on different render paths | Reproduce with matched and mismatched backends. Changing only the native queue failed to remove the pause. Retain the 6.3 DXVK default with native fallback. [Investigation](REGRESSIONS.md) |

The file and Lua numbers are medians of nine paired trials against the development baseline. See [loading](LOADING.md) for units and signatures and [rendering](RENDER.md) for the eight-pair AVX2 and SSE2 comparisons. The engine, filesystem and Lua calls remain on their required threads. Workers can process independent numeric snapshots, file reads and buffered frame times.

## Ideas left out

- A forced constant thread count overcommitted CPUs with restricted affinity. Use the permitted CPU set and leave unsupported topologies to Windows. [Scheduler](CPU.md)
- A hash alone cannot determine whether VGUI may skip an upload. A full scalar comparison cost more than the old approximation. Exact comparison uses a bounded buffer outside Quality.
- Skipping transparent text can change the cursor. The renderer forwards these calls. A late projection or stale camera also falls back to the original drawing path.
- A lower animation rate, skipped skies, forced content exclusions and a reduced shadow refresh rate were excluded from Quality. Performance modes identify visible compromises.
- Permanent Lua instrumentation perturbs every frame. Use the timed profile and keep expensive sorting off Present.
- Rewriting a large graphics DLL before every sample inflated startup times. Keep the same verified backing file for a repeat start. Reboot-cold timing remains an open experiment.

See the [research log](RESEARCH.md) for other proposed changes, dependencies and references.
