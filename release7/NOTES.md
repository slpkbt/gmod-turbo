GMod Turbo 7.0.0 adds an English and Russian F11 panel, a searchable console and signed updates for the 64-bit Windows client.

## Install or upgrade

1. Close Garry’s Mod. Download [GModTurbo-x64.zip](https://github.com/slpkbt/gmod-turbo/releases/download/v7.0.0/GModTurbo-x64.zip) and compare its SHA-256 with the value below.
2. Extract the entire archive outside the game folder. From PowerShell in the extracted **GModTurbo-x64** folder, run `.\install.ps1`. Use `-GModPath` to specify your Garry’s Mod installation if needed.
3. Launch the 64-bit game and press **F11**. Start with **Quality**. Open the pause menu first for mouse control.

Users on 6.x need the installer once. It preserves existing settings and takes a snapshot. Resolve any conflict with another mod using `bin/win64/d3d9.dll` first. The initial installer replaces that file after backup. Keep the extracted scripts. With the game closed, `.\uninstall.ps1 -Rollback` undoes the last managed installation.

## What changed

- Quality keeps regular shadow, animation, sky, particle and content loading paths. The other profiles allow explicit visual trade-offs.
- The renderer invalidates cached state on device changes. Frame-time statistics are processed off the render thread.
- Startup and join work uses bounded read plans and caches. Changing servers cancels obsolete FastDL work.
- The new panel supports search, live telemetry and profile import and export. The console filters and groups large logs.
- Automatic checks use GitHub Releases. The helper verifies a signed manifest and package before staging. Download and installation require your consent. Replacement waits until the game exits.

## Performance and verification

The earlier 7.0 Quality release candidate reached a median **230 FPS** with 384 frozen props, compared with 187 on 6.3.0 and 137 on Vanilla. With 112 moving props the medians were 313, 286 and 191 FPS respectively. Each of these tests used six runs per version on gm_construct at 1080p with a Core i5-13600KF and RTX 5060.

The measurements cover the candidate before the final updater, FastDL and console changes. The final ZIP was built twice with identical bytes. Five signed local upgrades completed in the real game, including replacement after exit and startup confirmation. Manual installation over 6.3.0 and a full restore also passed.

## Known limitations

- Small local scenes do not represent populated servers. The NPC scene took longer to load than in 6.3.0. Memory use was above Vanilla.
- The separate local SRCDS connection timed out in the test environment, including on Vanilla. Listen-server loading and re-entry worked. Dedicated-server timings are unavailable.
- The updater needs .NET Framework 4.8 and a managed installation. A proxy that cannot load at all requires manual rollback.
- The optional DXVK backend depends on the graphics driver. Set `UseDXVK=0` in the Render section and restart for native D3D9.

[Readme](https://github.com/slpkbt/gmod-turbo/blob/v7.0.0/README.md) · [Benchmarks](https://github.com/slpkbt/gmod-turbo/blob/v7.0.0/BENCHMARKS.md) · [Update and recovery guide](https://github.com/slpkbt/gmod-turbo/blob/v7.0.0/release7/UPDATES.md) · [Изменения на русском](https://github.com/slpkbt/gmod-turbo/blob/v7.0.0/release7/CHANGELOG.md)

**SHA-256** · GModTurbo-x64.zip

```text
4b3963db9ae32dca087902a1ce353574ea4d991b07381d27da7f45ff1a71fe89
```
