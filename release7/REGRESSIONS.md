# Loading regression investigation

## Why the first comparison showed a 17% slowdown

The original warm Sandbox comparison measured **1.897 s** from the map request to the first world frame in 6.3.0 and **2.225 s** in an early 7.0 configuration. The difference was **+17.3%**. Both measurements are real. The baseline used DXVK and the candidate used native D3D9. There were five starts in each group. The tests also ran at different times.

The [66 diagnostic starts](diagnostics/loading.csv) include the initial groups, a four-way comparison, an isolated material queue experiment and a repeat-start check. These measurements predate the final build. See [BENCHMARKS.md](../BENCHMARKS.md) for the released configuration.

## Separate the version from the graphics path

In the 24-start `joinab` experiment, each of six rounds included four combinations. Suffix 0 means native D3D9 and 1 means DXVK. Durations in seconds are column medians. The median of a sum can differ from the sum of its medians.

| Version and backend | Queue | Process to menu DOM | Request to Lua | Lua to entities | Entities to render | Request to render | Process to render |
|---|---:|---:|---:|---:|---:|---:|---:|
| 6.3 native | −1 | 1.278 | 1.034 | 0.876 | 0.261 | 2.203 | 3.834 |
| 7.0 native | −1 | 1.285 | 1.039 | 0.885 | 0.263 | 2.225 | 3.874 |
| 6.3 DXVK | −1 | 1.838 | 1.073 | 0.882 | 0.086 | 2.003 | 4.239 |
| 7.0 DXVK | 2 | 1.846 | 0.962 | 0.847 | 0.075 | 1.868 | 4.021 |

| Comparison, 7.0 minus 6.3 | Median paired request to render | Range | Faster rounds |
|---|---:|---:|---:|
| Native vs native | +16 ms | −138 to +165 | 3/6 |
| DXVK vs DXVK | −134 ms | −230 to +68 | 5/6 |
| Native vs DXVK | +195 ms | +37 to +413 | 0/6 |

In the mixed comparison the median paired increase **after InitPostEntity** was 178 ms, with a range from 149 to 191 ms. One instrumented native trace spent about 170 ms between the first world marker and Present. The corresponding DXVK trace spent about 7 ms there. Those two traces locate a delay without identifying a specific engine lock, GPU fence or driver function.

## Controls and decision

1. Changing the native material queue from −1 to 2 gave 249.8 and 249.7 ms from entities to render, six launches each. The queue change alone did not remove the native delay.
2. The first harness rewrote the DXVK DLL at each start. In a separate ten-start check preserving the file, the menu appeared at 1.260 s native and 1.386 s DXVK. The map took 2.313 and 1.956 s respectively. Process to first frame was 3.938 and 3.722 s. File identity and cache state matter for judging the trade-off.
3. New installations retain DXVK as in 6.3. A user can choose native D3D9. The harness moves the same verified DXVK file aside for Vanilla and restores it on demand. An ambiguous pair of files stops the test.

There is no evidence here for a universal 17% penalty in 7.0. Native and DXVK can still trade menu latency, first-frame latency and steady-state throughput on a given PC. Queue mode differed in the two DXVK configurations. These runs cannot establish the cost of a single code change.

## Other observed costs

- Console ingestion with a forced window update rose from 0.89 to 1.97 ms for 10,000 messages in the [development fixture](CONSOLE.md). Keep this separate from rendering the log.
- Exact filesystem keys use roughly 3.38 MiB of additional static storage. The bounded VGUI texture comparison buffer reserves up to 4 MiB. Actual process working sets are reported with the gameplay results.
- Locking the Windows session changed the measured frame rate during the first long run. The release comparison records session state and rejects transitions within a run or mismatched conditions. A locked desktop cannot validate displayed frame rate.
