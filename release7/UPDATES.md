# Updating GMod Turbo

The managed Windows installer is required. Versions 6.x have no built-in updater. Install 7.0.0 once using the extracted installer. Existing settings and the rollback snapshots stay on the PC.

## What the game does

1. The updater reads public [GitHub Releases](https://github.com/slpkbt/gmod-turbo/releases). A check runs asynchronously after startup. The cache lasts six hours. **F11 → Updates** lets you check manually, turn automatic checks off or change the channel. GitHub rate limits still apply to manual requests.
2. Stable excludes drafts, prerelease flags and SemVer prerelease suffixes. Experimental allows published prereleases. Older or equal versions and releases without the required update assets are ineligible. No GitHub account or token is required.
3. A notification gives the current and offered versions, release date, size and notes. **Remind me later** defers the next automatic offer for 24 hours. **Skip this version** suppresses that version. Manual checks can show both again.
4. **Update now** authorizes a download. The helper verifies the manifest signature, ZIP digest, size, layout, x64 binaries and individual payload checksums. It prepares a backup. No installed binary is changed at this point.
5. Choose **Install on exit** or confirm a Steam restart. Cancelling, closing the game before that decision or letting the 15-minute decision window expire leaves the installed version in place. If the game has an active confirmation dialog, finish closing it normally. The helper never forces the game to stop.
6. The worker waits on the original game process, verifies staged and installed files again, then replaces the product binaries. It can replace its own installed copy. The new DLL confirms initialization after 30 successful presentation calls. This checks that the rendering path started and does not indicate that a map finished loading.

## Recovery

The installer keeps its journal and snapshots under `bin/win64/_gmod_turbo_v7`. The updater log is `updates/update.log` below that directory. The settings file, DXVK configuration and saved profiles are preserved during automatic updates. Changed or unowned binaries cause the transaction to stop.

If installation fails after replacement begins, the worker attempts to restore the snapshot. An interrupted transaction is recoverable on the next launch. If the new watcher starts but cannot confirm initialization within two minutes, the worker waits for game exit before restoring the previous version. A failed release is suppressed for automatic retries. There is no service or scheduled task.

If the game cannot load the DLL at all, it cannot start that watcher. Close the game, open PowerShell in the saved package and run the rollback script. Check the log first to avoid undoing another update after a successful automatic recovery.

~~~powershell
.\uninstall.ps1 -GModPath 'D:\SteamLibrary\steamapps\common\GarrysMod' -Rollback
~~~

Use the actual game path. Keep the installer and snapshot directory. For a full uninstall omit `-Rollback`. Files that changed outside the installer should be reconciled before retrying.

## Release engineering

The [signing guide](SIGNING.md) covers Windows builds and GitHub Actions. The [feed](FEED.md), [transaction](TRANSACTION.md), [UI](UPDATE_UI.md) and [independent integration test](UPDATE_REVIEW.md) describe their individual checks.

The real game test uses a separate key and a loopback endpoint compiled into a test-only prerelease. It serves a fresh binary from the release tree with a separate local signature. Do not reuse a test key for published releases. The lab copy must be isolated, have a clean managed-installation state and contain the marker specified in [the game lab](../tests/game_lab.py).

~~~powershell
$root = (New-Item -ItemType Directory -Path 'dist/update-test').FullName
$pub = Join-Path $root 'test-public.xml'
$key = Join-Path $root 'test-signing.dpapi'
.\scripts\new-update-key.ps1 -PublicPath $pub -PrivatePath $key
.\build.ps1 -OutRoot "$root/from" -LabPort 38271 -LabVersion 7.0.0-rc.1 -LabPublicKey $pub -LabProbe
.\build.ps1 -Offline -OutRoot "$root/to"
.\scripts\update-manifest.ps1 -OutRoot "$root/to" -Version 7.0.0 -PublicPath $pub -SignKey $key
python -B tests/update_game.py $game "$root/from" "$root/to" "$root/results" --cycles 5
~~~

The harness drives the same menu actions in the test-only build. It requires real in-game screenshots and a mapped DLL before exit, verifies file digests, then launches the replacement and checks its journal. It also exercises cancellation, skip and reminder decisions. The production build has no loopback endpoint or automated button presses.
