# 7.0.0 release record

- **Passed** — isolated build from the revision under review, separate 6.3.0 reference, repeatable ZIP, signed metadata and file ownership checks.
- **Passed** — [126 archived launches](../BENCHMARKS.md) with interrupted or unmatched rounds separated. Performance applies to the earlier candidate.
- **Passed** — [configuration, installation, automatic updates, rollback, rendering, local game and input tests](VERIFICATION.md).
- **Passed** — [Quality policy](RENDER.md), [design](UI.md), localization matrix, console and native backend fallback. Pixel parity across every scene remains unverified.
- **Passed** — [engineering review](MODULE_AUDIT.md), [candidate review](RC_REVIEW.md), [experiments](EXPERIMENTS.md), [map regression controls](REGRESSIONS.md) and independent follow-up. The final changes cover stale FastDL writes, console shortcut repetition and interrupted rollback.
- **Failed in the lab** — separate SRCDS connection on Vanilla and Turbo. The issue is disclosed in the release notes.
- **Unverified** — public multiplayer performance, unassisted Steam restart, hardware input latency, long-term stability and reboot-cold startup.

[Installation](INSTALL.md) · [Signed updates](UPDATES.md) · [Release notes](NOTES.md)
