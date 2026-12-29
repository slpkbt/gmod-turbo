# Update ownership

- The settings panel reads an immutable view. Presentation only tests the expiry of the passive notification when the panel is closed. Downloads and ZIP processing never run in the render callback.
- The existing watcher publishes configuration, serializes actions and starts one bounded helper. It validates the SHA-256 of the helper it launches, including the cached copy used for recovery. The process gets a version and action, never a download URL from player input.
- The helper obtains releases, verifies the signed manifest and stages only product files. It waits for the original game process handle before replacing binaries. It runs from a separate copy so that the installed helper itself can be replaced.
- Manual installation and automatic upgrades use the same ownership records, snapshots and setup lock. Profiles, language, the INI and DXVK configuration remain user-owned. Previous release data is retained for rollback.
- The first startup after replacement must load the selected version and reach 30 Present calls. The worker checks the file set again before confirming the transaction. If startup fails after the watcher has begun, it rolls back after process exit. If a damaged machine cannot load the proxy at all, use the manual rollback script. There is no resident service or task at logon.
