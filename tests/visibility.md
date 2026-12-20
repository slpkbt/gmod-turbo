# Parallel visibility preview

The proxy distributes BSP projection over the existing worker pool. Each worker writes a private range. The rasterizer consumes ranges in their original order and bins triangles by overlapping screen bands. Additional band splits reproduce serial edge increments at the boundary. Large static prop batches overlap bounds gathering on the game thread with visibility checks on immutable ranges. Workers never call entity methods. There is no delay of one frame and no change to distances or resolution.

## Reproduce

Build with build.ps1. For the kernel test use Zig on Windows and supply a local, uncompressed Source BSP.

```powershell
zig c++ -target x86_64-windows-gnu -O3 -UNDEBUG -std=c++20 tests/render_bench.cpp -o dist/render_bench.exe
dist/render_bench.exe $map 4
dist/render_bench.exe $map 4 sse
dist/render_bench.exe $map 0
dist/render_bench.exe $map 4 auto 2300 0
```

The test compares the depth and mip arrays for 180 camera matrices and verifies batched prop decisions. It then times 1800 changing views per mode. The optional final arguments are inter-frame delay in microseconds, worker CPU mask in hex and caller CPU mask in hex. With a delay it times 360 views per mode. These are CPU kernel timings only.

For a client comparison, launch with `-turboab +map gm_construct`, use a repeatable moving camera and keep game focus unchanged and wait for eight ten-second intervals after initialization. Run `python scripts/compare_visibility.py path/to/gmod_turbo.log`. The override expires automatically. A stationary camera may reuse visibility without any work. Repeat on the desired scene. Similar draw counts alone do not guarantee identical scene content or clock speeds.

- `Telemetry.FrameProfile` adds frame percentiles and average CPU stage wall times to the existing stats log. Requires LogStats. Join time overlaps other stages. Cycle measures the wrapped Lua interface cycle only. Present measures the CPU call, not GPU execution.
- `DeepTurbo.ParallelProjection` selects baseline (0), automatic (1) or forced parallel for eligible work (2). Existing large-batch parallelism remains available in baseline. Automatic mode evaluates wakeup and wait costs every 512 eligible jobs per workload class. It requires at least a 10% measured reduction.
- `CPU.PinVisibilityWorkers` defaults to 0 for OS scheduling of visibility workers. Set to 1 and restart to restore the previous fixed affinity.
- `DeepTurbo.PipelineStaticProps` controls overlap for batches of at least 1024 entries with workers available. Mode 0 disables overlap.
- `scripts/sample_game.py` uses Python with psutil, PowerShell 7 and optional nvidia-smi. Windows 3D counters are process-specific. NVIDIA utilization and power cover the device. Missing counters do not imply zero load.

The preview does not replace the engine material system or submit concurrent D3D9 draw calls. Check water, mirrors, shadows, dynamic props and scene transitions in the target game mode before a public release.
