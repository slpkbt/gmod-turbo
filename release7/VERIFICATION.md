# GMod Turbo 7.0.0 verification

Windows x64, public Garry’s Mod build 27128702. The test client and dedicated server were isolated copies. The original Steam installation was left alone. [Candidate performance measurements](../BENCHMARKS.md) and functional tests below cover different builds.

## Package and client

| Result | Check | Observation |
|---|---|---|
| Passed | Two Release builds | Identical ZIP bytes, four x64 PE files, twelve required exports, manifest verified against the pinned public key. |
| Passed | Manual upgrade | Installed the package over a build from the 6.3.0 tag. Preserved the INI and DXVK configuration. The first loaded DLL identified itself as 7.0.0. |
| Passed | Re-entry | A single QHD Sandbox process rendered gm_construct twice. Request to first frame took 2.027 s initially and 1.392 s after disconnect and a new local map request. One functional check, no server speed comparison. |
| Passed | Uninstall | The five previous files returned byte for byte, and the new helper was absent. [Hashes](diagnostics/legacy.json) |
| Passed | Release input | Minimize and restore, F11 open and close, console open, command input and echo, windowed 1920×1080 → 1280×720 → 1920×1080 and normal exit. The test sent window messages to its own game process. |
| Unverified | Console close after the mode switch | No separate close event was observed by the test. |
| Passed | Visual test build | All 14 in-game steps, including switching Russian and English, export and import, Quality, Balanced, Performance, Custom, reset, pinned loading display and a brief F11 press. The overview images came from this instrumented build. The graphics page uses a UI fixture. |
| Passed | Automated checks | 50 build and test stages in [verify_rc](../tests/verify_rc.py), including game console ABI, native and DXVK devices, factory fallback, configuration, rendering policy, queues and loading. The UI matrix checked 3,640 screen combinations and eight D3D9 update notice readbacks. |
| Failed | Separate SRCDS join | The unmodified client and 7.0.0 both timed out. A unique loopback owner, matching protocol 24, ready Sandbox map and active UDP diagnostics were confirmed. The client logged repeated connection requests. No matching request or reply appeared in the server console. This does not establish where traffic stopped. No remote join or reconnect timing is reported. |

## Signed updates

The [record of all eight cases](diagnostics/updates.json) contains before and after SHA-256 values for the proxy, updater, probe and DXVK, configuration digests, client exits and the worker stage log. A test-only 7.0.0-rc.1 read a loopback feed signed with a separate laboratory key. The ZIP was identical to the publication package. The public channel uses its own signature.

- **5/5 passed**. Each old DLL stayed mapped and unchanged while installation was scheduled. After process exit the helper replaced the files, including itself. The new game loaded 7.0.0, displayed 30 successful presentation calls and confirmed installation. Every measured process exited normally. Configuration, profiles and language choices survived.
- **3/3 passed**. Cancel after staging, defer and skip left the installed binaries intact. For skip, a cached release can still match the version query. The watcher suppresses the offer. The next launch verified that UI decision.
- **Passed**. Thirty offline feed checks, transaction and installer tests on Windows, including invalid signatures, damaged archives, offline responses, API limits, denied writes, locks, interrupted replacement, simulated insufficient space and rollback. The packaging tests passed in Windows PowerShell 5.1 and PowerShell 7.7.
- **Limitations**. The five cycles used install-on-exit followed by an explicit relaunch. The Steam restart button was not exercised end to end. If the DLL fails before starting the watcher, use manual rollback. Long multiplayer sessions, visual parity across every add-on, physical input latency and a post-reboot cold start remain unverified.

[Update procedure](UPDATES.md) · [Transaction tests](TRANSACTION.md) · [Independent review](UPDATE_REVIEW.md) · [Troubleshooting](REGRESSIONS.md)
