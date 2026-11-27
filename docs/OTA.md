# Signed OTA

## Stable updates

Select the firmware version in the LAN dashboard to check for a stable release.
The installation dialog appears when a newer release is available. Select
**Install** to confirm the exact version. Keep the door stationary. The
ESP32 downloads the signed app directly over HTTPS and may restart for HCP
qualification before installing it. The update requires live bus feedback and
matching ULP firmware. The dashboard shows progress at the bottom of the
screen and verifies the boot slot after probation.
If its clock is unset, the ESP32 synchronizes with `time.cloudflare.com`
to validate the HTTPS certificate.
If the connection is lost, check the recorded status before another attempt.

## Bootstrap and LAN updates

Install the first stable image on `0.7.58-dev` using the LAN client below.
The dashboard update control is available after this migration.

Check `GET /ota/status` before building for a live device. It reports
`development_ota`, `update_blocked`, `busy` and `pending_verify`. The
running firmware decides whether it can admit an update.

[Build, sign and verify](BUILD.md) once. Use the exact signed bundle and the
device's LAN origin. The first command checks the bundle and makes only
GET requests. The second can restart the running image, qualify scratch flash
and install the update.

```sh
python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/example --check
python3 scripts/deploy-ota.py http://192.0.2.10 dist/ota/example
```

`POST /ota` accepts the signed binary with exact `Content-Length` and
`Content-Type: application/octet-stream`. Send the token from `GET /session`
in `X-Setup-Token`, the device's HTTP origin in `Origin`,
`X-Confirm-OTA: UPDATE` and `X-OTA-Mode: development`. The version must be
strictly newer and the profile and transport must match. Use the deployment
client for ULP bundles. The public bootstrap build `0.7.58-dev` admits
a newer signed stable image with the same profile and transport. Stable
firmware rejects development images. UART requires a fresh drive pause receipt.
ULP requires current-lifetime restart and scratch-flash evidence, live bus
continuity and a matching signed resident contract.

During upload, reboot and probation the HCP owner processes neutral replies
with motion inhibited. Signature verification precedes boot selection. The
pending app needs 30 seconds of continuous health inside a 60-second probation
window. Failed probation rolls back. Confirm `pending_verify: false` and compare
the running ELF SHA from `/diagnostics` with the signed artifact.

After a lost response, inspect the attempt and running slot. Start a new
upload only after an explicit safe abort. For ULP blocks, use `/debug/ulp`,
`/debug/ulp/flash` and the refusal reason in `/ota/status`. Recovery of a failed
attempt or uncertain selection must reconcile the running image and renew its
proofs. A changed ULP binary needs a [kernel handoff](ULP_KERNEL_OTA.md).

USB recovery requires the confirmed board, the drive powered off and a verified
backup of NVS and boot selection.
