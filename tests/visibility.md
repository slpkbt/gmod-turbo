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
- `DeepTurbo.PipelineStaticProps` controls overlap for large batches with workers available. Mode 0 uses the serial prop path. With Hi-Z active, the parallel threshold is 512 handles.
- `scripts/sample_game.py` uses Python with psutil, PowerShell 7 and optional nvidia-smi. Windows 3D counters are process-specific. NVIDIA utilization and power cover the device. Missing counters do not imply zero load.

The preview does not replace the engine material system or submit concurrent D3D9 draw calls. Check water, mirrors, shadows, dynamic props and scene transitions in the target game mode before a public release.

## 7.0-dev scene preparation

- ParallelScene uses the persistent pool for BSP material classification, mesh preparation, current-view model box projection and ordered compaction of the array supplied to DrawStaticProps. The model cache validates exact origin, bounds and camera identity. A depth test may be reused only within the same software depth generation and with identical geometric inputs.
- QueuedMaterials requests mat_queue_mode 2 on DXVK with at least four fast cores through EnableMulticoreCVars. Disabling it restores automatic mode. It also controls the choice between scheduling hints and the older fixed worker mask at startup.
- TrimMaterialUploads removes identical prefixes and suffixes from contiguous shader constant writes on DXVK with EnableShaderConstCache. State blocks bypass this optimization. Draw order, shader selection, sampler settings and texture resolution are unchanged.
- The Source material system retains shader binding and draw execution. Workers only read copied geometry and opaque handle values. They do not invoke Lua, Source object methods or D3D9.

Correctness checks without timing runs, after building the project and setting $map to a local gm_construct.bsp file

~~~powershell
zig c++ -target x86_64-windows-gnu -O3 -UNDEBUG -std=c++20 tests/render_bench.cpp -o dist/scene_checks.exe
foreach ($workers in 0,1,2,4) { dist/scene_checks.exe $map $workers check }
dist/scene_checks.exe $map 4 check-sse
zig c++ -target x86_64-windows-gnu -O3 -UNDEBUG -std=c++20 tests/material_commands.cpp -o dist/material_checks.exe
dist/material_checks.exe
~~~

### Reading the 7.0-dev.3 profile

With FrameProfile and stats enabled, SOURCE samples approximately one in sixteen main-thread passes. The numbers include blocking time within intercepted calls. Nested measured stages are subtracted from their parents. Unhooked work is absent. LUA reports inclusive event durations over its own frame interval and can overlap SOURCE. Do not sum the two rows.

workerPropBoxes counts speculative projections performed on worker threads during the reporting interval. It excludes main-thread slices. A stationary view can reuse projections and report zero. Each small batch still validates the current origin, bounds and matrix generation before using a projection or a depth-test result. The renderer owns draw order, materials, callbacks and submission.

The scene fixture exercises a 319-entry batch with camera movement, repeated views, changed positions, null handles, shadow and wireframe bypasses. Compare with the serial path on the same BSP. A visibility benchmark measures only the software depth pass, not whole-game FPS.


### 7.0-dev.4 pose preparation

For cached moving skeletons, ParallelScene can translate matrices on a dedicated CPU worker. It processes a bounded queue with at most one outstanding request per slot. The animation hook supplies numeric offsets. Workers never call an entity or Lua method. A pose refresh invalidates the result and rotates storage if the previous input is still in use. SetupBones checks the existing cache policy and exact displacement before consuming output. Late results use the original synchronous calculation. The additional banks reserve about 24 MiB on supported machines.

SOURCE reports the actual pass count, poseJobs submitted and poseHits consumed. One result can serve several draws. Convert a sampled ms/pass estimate to ms/frame by multiplying by passes and dividing by the corresponding FRAME n. With earlier builds, sampled times 16 approximates passes. Compare only corresponding windows and omit map loading.

If no timed event reached the hook dispatcher, the client samples registered handlers for one interval and restores each unchanged entry. Some custom hook implementations expose copies, so an empty report does not rule out Lua cost. MAIN uses the existing spike sampler for a short window of ordinary frames. Module shares include blocked samples and cannot be added to SOURCE time.

The scene checks exercise the real cache hook with a fake renderable, compare matrix bytes, and cover stale inputs, queue saturation, storage rotation, new masks and shutdown. Run the Lua fixtures with python tests/darkrp_hotpath.py using lupa with LuaJIT 2.1.

### 7.0-dev.8 scene and loading checks

The shadow callback can submit one private software depth pass. In SOURCE, earlyDepth counts launches, depthUsed counts completed depth buffers imported, and projectUsed counts intermediate projections reused when rasterization is still running. earlyBoxes counts imported bounds results. Each later draw still validates current origin and bounds. No engine handles are passed to that worker. Check both maps with moving cameras, a changed key, and the original serial fallback.

Boot reads use up to six threads. Local model, material, sound and icon reads use up to three background threads during connection and stop on spawn. The cache/lua workers also decompress recent files during connection. Disk hits require identical compressed bytes. The staging budget is 64 MiB and no script is executed by the reader. Compare connection intervals using FastJoin and keep them separate from playing time.

The optional ParallelScene checksum path verifies the client implementation on text and binary data first. ASSETS reports large checksum calls, input bytes, worker blocks and total elapsed time. The caller must receive the checksum before returning to Lua.

Build the C++ tests with assertions enabled on x64 Windows. Pass the game root to read_ahead, optional uncompressed GMAD files with trailing CRC to asset_crc, and one or more local cache/lua files under 64 KiB to lua_ahead. Link lua_ahead with the same LzmaDec object used in the DLL. These tests read local fixtures without modifying them.

### 8.0-dev.6 model arrays and material producers

Build render_bench with assertions enabled. Run `scene_checks.exe engine-image <engine.dll>` on the supported local Win64 image. This reads the PE as data, checks the binding and rejects altered copies in memory. It never loads the DLL. The game falls back to its own static prop manager on unknown versions. Set `NativePropCommands=0` under `[DeepTurbo]` to force that path.

Run `scene_checks.exe <map.bsp> 4 check-props` and repeat the correctness checks with `check-sse`. Tests check command order, skin, instance, lighting and transform pointers, stale snapshots, camera and preset changes, shadow passes and unsupported material or debug modes. Worker input includes opaque numeric identities. Only the owner can dereference live objects or submit to the renderer. The timing fixture compares a simulated fixed-size array setup with already prepared results. It excludes the asynchronous cost and actual model rendering.

Run `scene_checks.exe <map.bsp> 4 depth-ab` to compare background depth readiness with one worker (0), adaptive projection assistance (1), and adaptive projection and raster assistance (2). The test includes wakeup and synchronization. Run material_commands separately for multithreaded cache handoff, overlap and shader constant equivalence.

Check the in-game log for `Static model array | ABI=verified` and then inspect SOURCE. `nativeCommands` counts static records sent through the verified array path. `workerCommands` counts records prepared by pool threads and accepted prepass records, including repeated uses. `packetHits` counts exact packet reuse. `splitRaster` counts jobs where a helper actually ran depth rows. An ABI match alone does not show use or a frame rate improvement. Compare frame times and images in the same scene with and without the feature, including motion, alternate skins, shadows, mirrors and material overrides.
