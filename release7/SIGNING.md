# Signing a Windows update

The updater trusts the public key in [updater/public.xml](../updater/public.xml). Each build embeds it in `GModTurbo.Update.exe`. The DLL also records the SHA-256 of that executable. Ship both binaries from the same build, including when only the updater changes.

## Configure signing once

Restrict creation and updates of `v*` tags to trusted maintainers. Review changes to the release workflow and signing script before tagging.

In the official repository, add an Actions repository secret named `TURBO_SIGNING_KEY`. Use a single line of base64 encoding the unencrypted DER PKCS#8 bytes of the existing 3072-bit RSA private key. The key must match the public key already shipped to players. PEM headers, a password-protected key and the encrypted contents of a Windows `.dpapi` file are incompatible. Keep the private key out of the repository, build artifacts and logs.

[The key generator](../scripts/new-update-key.ps1) is for a new trust root or an isolated test setup. Generating another key for a routine release would leave installed clients unable to verify it. Plan a key migration while the previous signing key is still available.

## Prepare a release

1. Update [VERSION](../VERSION) and [CHANGELOG.md](CHANGELOG.md) in the release commit. Use `7.0.1` for a stable build or a version such as `7.1.0-rc.1` for a preview.
2. Push the corresponding tag, such as `v7.0.1`. The tag must match the version exactly, including case and the leading lowercase `v`.
3. Check the [release workflow](../.github/workflows/release.yml). It calls [CI](../.github/workflows/ci.yml) to build twice, compare ZIPs, manifests and checksums, inspect the binaries, and test installation and recovery. A fresh runner signs the manifest and checks the signature against the embedded key's source. A wrong key or changed manifest fails the job.
4. Review the draft notes, channel and all four assets below. Test the package before publishing the draft. Preview versions carry the GitHub prerelease flag. The stable channel skips previews and all clients skip drafts.

| Asset | Purpose |
| --- | --- |
| `GModTurbo-x64.zip` | Installer and complete update payload, including the updater |
| `GModTurbo-x64.zip.sha256` | SHA-256 for manual verification |
| `turbo-update.json` | Schema 1, version without `v`, target `win64`, ZIP size in bytes and lowercase SHA-256 |
| `turbo-update.sig` | 384-byte RSA PKCS#1 v1.5 signature with SHA-256 over the exact UTF-8 manifest bytes |

Verification runs without creating a draft for `v7.0.0` (released manually), manual workflow runs, forks and repositories without the signing secret. The workflow refuses to modify an existing release or draft. After a partial upload, check the draft and all four files before publishing. Use a new version for any change to a published package.

## Sign locally

For a manual release, run PowerShell 7.2 or later on Windows as the user who created the matching DPAPI-protected key. From a clean checkout with a fresh output directory, run

```powershell
.\build.ps1 -SignKey "$env:LOCALAPPDATA\GModTurbo\release-v7.dpapi"
```

The default output directory is `dist`. Upload the four files together, unchanged. An ordinary unsigned build produces the ZIP, checksum and manifest only. The updater requires a valid signature before it downloads the ZIP.
