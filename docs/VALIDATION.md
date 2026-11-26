# Validation

| Layer | Evidence |
| --- | --- |
| Host | Contract, protocol, runtime adapter, sanitizer and UI checks. |
| SDK | Pinned UART, ULP and signed resident-bridge builds. |
| USB | Physical identity, checked flash readback and NVS preservation. |
| Drive and clients | Actual HCP timing, OTA continuity, door and lamp feedback in Apple Home. |

Use [build scripts](BUILD.md) and record results against the tested commit
or ELF. Earlier E4 B1 testing confirmed connected ULP OTA on 0.7.44-dev and
door and lamp control in Apple Home. That evidence applies to the tested
firmware and installation. A later bridge upload stalled and retained the
failed-attempt guard. Its transport failure cause remains unknown.

**E4 B1 cold start** may require a manual BUS scan (menu 37, parameter 01).
The startup reply requirement and missing automatic registration remain
unverified. The sanitized [manual-scan fixture](../test/fixtures/hcp/README.md)
replays neutral replies.

For live OTA, confirm fresh HCP polls, current restart and scratch-flash
proofs when using ULP, and the running ELF after probation. Verify existing
pairings and actual door and lamp feedback on the drive.
