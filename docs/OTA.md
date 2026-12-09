# Signed OTA

## Stable updates

Select the firmware version in the LAN dashboard to check for a stable release.
A newer release opens a confirmation dialog. Select **Install** to start the
update. When a previously valid drive check is over 500 ms old, the button reads
**Check and install**. The dashboard checks the drive again before closing the
dialog. If the drive is moving or its status is too old, the offer stays open
for another attempt. A device session change requires a new offer.
The dashboard shows progress at the bottom of the screen and verifies the boot
slot after probation. Keep the door stationary when connected to the drive.
The ESP32 downloads the signed app over HTTPS and may restart for HCP
qualification. Installation requires either live bus feedback with matching ULP
firmware or a verified, fault-free ULP resident after at least 5 seconds of HCP
bus silence (disconnected AtomS3 Lite).
If its clock is unset, the ESP32 synchronizes with `time.cloudflare.com`
to validate the HTTPS certificate.
If the connection is lost, check the recorded status before another attempt.

## LAN updates

Check `GET /ota/status` before building for a live device. It reports
`development_ota`, `update_blocked`, `busy` and `pending_verify`. The
running firmware decides whether it can admit an update.

[Build, sign and verify](BUILD.md) once. Use the exact signed bundle and the
device's LAN origin. The `--check` command validates the bundle and makes only
read-only requests (`GET /session`, `POST /mcp` for `get_diagnostics`, and
`GET /ota/status`). Use `--roundtrip` before pushing firmware changes to qualify
and deploy the candidate, verify candidate diagnostics, ULP qualification, and
`POST /ota/stable/check` (`X-OTA-Stream-Probe: 1`, which exercises the HTTPS
release stream headroom without writing flash), and restore the baseline via
`X-OTA-Rollback: previous-slot`. The default command performs a one-way
qualification and update:

```sh
python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/example --check
python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/example --roundtrip
python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/example
```

`POST /ota` accepts the signed binary with exact `Content-Length` and
`Content-Type: application/octet-stream`. Send the token from `GET /session`
in `X-Setup-Token`, the device's HTTP origin in `Origin`,
`X-Confirm-OTA: UPDATE` and `X-OTA-Mode: development`. The version must be
strictly newer and the profile and transport must match. One narrow exception
applies exclusively to authenticated LAN `POST /ota` (`UploadMode::Development`,
never Stable HTTPS OTA): sending `X-OTA-Rollback: previous-slot` admits a signed
`stable` image whose version and `app_elf_sha256` exactly match the confirmed
`stable` application still residing in the inactive OTA slot, while preserving
all signature, channel, profile, ULP-contract, and ULP-proof checks. Use
the deployment client for ULP bundles. Stable firmware rejects development
images.
UART requires a fresh drive pause receipt.
ULP requires either current-lifetime restart and scratch-flash evidence with
live bus continuity and a matching signed resident contract, or a verified
fault-free ULP resident with at least 5 seconds of continuous HCP bus silence
(disconnected AtomS3 Lite, without running live-bus restart/scratch-flash
probes). Disconnected updates retain motion inhibit and abort or roll back if
drive traffic appears during upload, boot selection, or probation.

During upload, reboot and probation the HCP owner processes neutral replies
with motion inhibited. Signature verification precedes boot selection. The
pending app needs 30 seconds of continuous health inside a 60-second probation
window. Failed probation rolls back. Confirm `pending_verify: false` and compare
the running ELF SHA from `/ota/status` with the signed artifact.

To protect scarce contiguous internal SRAM on ESP32-S3 during dual-stack
Matter + native HAP operation:

- Wi-Fi hot paths run from flash (`CONFIG_ESP_WIFI_IRAM_OPT=n`,
  `CONFIG_ESP_WIFI_RX_IRAM_OPT=n`), mDNS action queueing is capped at 8 frames,
  mbedTLS uses dynamic record buffers, and Matter BLE commissioning uses bounded
  peripheral-only NimBLE pools.
- While an OTA upload, stable release stream, or flash probe is active, non-OTA
  HTTP requests are shed with `503` and `Connection: close`, background mDNS
  refreshes and `io_task` probes/syslog forwarding quiesce boundedly, and
  `HeapWatch` excuses transient OTA allocations.
- Receive buffers and SHA state leave the stack before `esp_ota_end()`, and
  both `esp_ota_end()` and the deferred `esp_ota_set_boot_partition()` call run
  under OTA quiesce after waiting boundedly for two consecutive samples of at
  least 24 KiB (`24576` B) free internal heap and a 12 KiB (`12288` B) largest
  contiguous internal block before RSA-3072 signature verification.

After a lost response, inspect the attempt and running slot. Start a new
upload only after an explicit safe abort. For ULP blocks, use `/debug/ulp`,
`/debug/ulp/flash` and the refusal reason in `/ota/status`. Recovery of a failed
attempt or uncertain selection must reconcile the running image and renew its
proofs. A changed ULP binary needs a [kernel handoff](ULP_KERNEL_OTA.md).

USB recovery requires the confirmed board, the drive powered off and a verified
backup of NVS and boot selection.
