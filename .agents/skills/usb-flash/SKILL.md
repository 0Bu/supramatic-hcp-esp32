---
name: usb-flash
description: >-
  Explicitly requested signed USB bootstrap or recovery for AtomS3 Lite + A131
  preserving Wi-Fi, Matter, and HomeKit NVS partitions via the local web installer.
---

# Signed USB Bootstrap & Recovery

Use this workflow **only** when the user explicitly requests USB installation or recovery on an `atoms3_lite_a131` board. Reserve USB for initial installation and recovery; ordinary updates use `$ota` or UI stable HTTPS OTA.

## Safety rules

- Never run `esptool erase_flash` or overwrite `nvs` (`0x9000`), `matter_nvs` (`0x30000`), or `factory_data` (`0x50000`) without explicit user authorization and a verified backup.
- Never read or print the private signing key; pass `"$OTA_SIGNING_KEY_FILE"` by path only to an unchained `scripts/sign-ota.sh` invocation.
- `atoms3_lite_a131` is the only supported hardware.

## Steps

1. Build `homekit_matter` ULP firmware with the pinned SDK container:
   `make build` (or `scripts/matter-docker.sh scripts/ci-build-all.sh --transport ulp homekit_matter`)
2. Sign and assemble the offline bundle (unchained key path):
   `scripts/sign-ota.sh "$OTA_SIGNING_KEY_FILE" dist/ota/<unique-build> --profile homekit_matter --build-dir build/homekit_matter_ulp`
3. Verify the signed artifact inside the pinned Matter SDK container:
   `scripts/matter-docker.sh python3 scripts/verify-ota-artifact.py dist/ota/<unique-build>`
4. Serve the local Web Serial installer (`127.0.0.1:8765`, never accesses USB directly; checks flash geometry against `partitions.csv`):
   `python3 scripts/serve-installer.py --profile homekit_matter --build-dir build/homekit_matter_ulp --artifact-dir dist/ota/<unique-build>`
5. Let the user select the USB port in Chrome/Edge and choose **Flash** (NVS-preserving) or **Clean flash** (explicit reset only), then capture boot/setup verification separately from drive acceptance.
