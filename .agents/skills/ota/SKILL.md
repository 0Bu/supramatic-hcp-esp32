---
name: ota
description: >-
  Build, sign by key path, and run a local LAN OTA deployment to a named
  supramatic-hcp-esp32 board via scripts/deploy-ota.py, then verify confirmation.
---

# Local LAN OTA Deployment

Use this workflow when the user explicitly requests a local signed OTA build and deployment to a named `supramatic-hcp-esp32` board, or when executing the soft pre-push OTA round-trip before pushing firmware-relevant changes with an unchanged ULP kernel.

## Safety rules

- Never read, print, copy, or expose the private signing key (`"$OTA_SIGNING_KEY_FILE"`). Only pass it by path to an unchained `scripts/sign-ota.sh` invocation.
- Never use raw `curl -X POST .../ota` or retry blindly after a lost response; `scripts/deploy-ota.py` inspects `/ota/status` and `/debug/ulp*` before any guarded retry.
- Motion commands remain inhibited during upload, flash probes, reboot, and the 30s/60s probation window. Never trigger `POST /motion` during an OTA task.

## Steps

1. Check live device readiness first (`GET /ota/status` and ULP transport state) or run `--check` once the bundle is built.
2. Build the `homekit_matter` ULP firmware using the pinned Matter SDK container (or reuse `build/homekit_matter_ulp` if already built cleanly by `make check` / `scripts/check-local.sh` for the same source):
   `make build` (or `scripts/matter-docker.sh scripts/ci-build-all.sh --transport ulp homekit_matter`)
3. Sign to a fresh output directory (pass key by path only, unchained):
   `scripts/sign-ota.sh "$OTA_SIGNING_KEY_FILE" dist/ota/<unique-build> --profile homekit_matter --build-dir build/homekit_matter_ulp`
4. Verify the signed bundle inside the pinned Matter SDK container:
   `scripts/matter-docker.sh python3 scripts/verify-ota-artifact.py dist/ota/<unique-build>`
5. Run the read-only preflight check against the device origin (for example `http://supramatic-hcp-esp32.local`):
   `python3 scripts/deploy-ota.py http://<host> dist/ota/<unique-build> --check`
6. For the standard pre-push round-trip (deploys candidate `baseline -> candidate`, verifies diagnostics/HCP health, plain `/ota/stable/check`, ULP qualification + `X-OTA-Stream-Probe: 1`, and restores baseline via `X-OTA-Rollback: previous-slot`; accepts optional `--baseline-bundle <dir>`):
   `python3 scripts/deploy-ota.py http://<host> dist/ota/<unique-build> --roundtrip`
   For a one-way deployment or manual baseline recovery (`--rollback-previous-slot`):
   `python3 scripts/deploy-ota.py http://<host> dist/ota/<unique-build>`
   `python3 scripts/deploy-ota.py http://<host> dist/ota/<baseline-build> --rollback-previous-slot`
7. Report the observed pre/candidate/restored versions, OTA slots, probation confirmation, running ELF SHAs, and stream probe result (`stream_probe_ok`). Disconnected OTA is not connected-drive acceptance.
