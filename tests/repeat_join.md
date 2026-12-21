# FastBoot, repeat joins and background mounts in 8.0-dev.8

Build the C++ checks for Win64 with assertions enabled, using the same x64 C++20 compiler as the proxy. Link repeat_join, join_extract and lua_ahead with LzmaDec.o. Use a local output directory named dist for the test fixtures.

- Run `repeat_join.exe <game-root> <raw-map.gma>` with a local cache containing at least 16 small Lua files and a GMAD v3 archive containing a BSP. The test compares the same list of boot ranges with buffered reads and Windows prefetch requests. It also compares the recent-file scan and a repeat plan made from up to 1525 local cache files. Each hit must match an independent decode. The list represents a test workload and does not identify a particular server.
- Run `join_extract.exe <game-root>` to drive the production unpack callbacks with a mock network table, a bounded destination and local data. The mock Workshop covers partial lists and changed or failed items. No connection or actual mount is made.
- Run `material_files.exe` for the material metadata scope and `python tests/join_panel.py` for the loading panel with LuaJIT. Run `lua_ahead.exe <files...>` with files between 46 and 65535 bytes and `prewarm_plan.exe <archive-directory>` for the individual workers.

The material test also simulates a cached menu miss followed by an in-game mount without a search path notification. Models, materials and particles must become visible immediately to all three filesystem callbacks. Run `python tests/darkrp_hotpath.py` with LuaJIT to check deferred model preparation and material cache refresh.

## In-game checks

Keep the quality settings, server, map, addons and client build constant. Compare several full launches and joins under similar disk cache conditions. The current FastBoot banner measures proxy attach to Present number 30. Separately record time until the menu accepts input. The first join learns an archive and Lua file list on the first world frame. A timed-out load must not publish a list. Allow the low priority watcher to write the list before reconnecting.

On repeat joins watch planned, earlyHeaders, mapRequestedMiB and the disk hit count. The local file gmodturbo_joins.bin stores up to eight recent lists, with a numeric lookup key derived from the address when available. Connections without an address can use the last list for speculative reads. The live server and Steam still determine what gets mounted. RememberJoinFiles=0 under [FastJoin] disables learning and replay.

Compare time from connect to first 3D frame. Workshop ready is a milestone measured from connect, included in PreLua. The material durations and background operations overlap these intervals. Do not subtract benchmark times from whole-client timings. A successful prefetch request does not guarantee file residency. Verify a changed addon and a switch to another server separately.
