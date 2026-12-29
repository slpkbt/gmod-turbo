# Reproducing the release

Start from a clean checkout. Use a separate copy of the public x64 client and keep the originals outside the benchmark. Retain the game build ID, GPU driver, fixture hashes, adapter, frame cap and cache state. Do not apply fixture changes to the Steam installation.

1. Build the reference from 22a73fa. The intermediate 70c21a3 checkout used for component comparisons is a development build, not the public 6.3.0 release.
2. Build twice in separate empty output directories. See [packaging](PACKAGING.md) and [signing](SIGNING.md). Verify the DLL exports and both archives. Run the setup suite on a mock directory first.
3. Read [the test methodology](METHOD.md) and [public results](../BENCHMARKS.md). Record each process separately, including failed exits. Keep raw client logs private. Never mix different cameras, drivers, launch flags or builds in one result group.
4. Review [regressions](REGRESSIONS.md), [the release checklist](RELEASE_CHECKLIST.md) and [update recovery](UPDATES.md). Repeat map, reconnect, D3D9 reset, user configuration and upgrade tests after any relevant change.
5. Verify the published ZIP against its signed manifest, test a clean install and a previous compatible update client, then confirm that the current release no longer offers itself. Use a new version for any change to published binaries.
