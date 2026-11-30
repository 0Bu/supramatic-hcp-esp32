# supramatic-hcp-esp32

Use **supramatic-hcp-esp32** as the project and product name. Wi-Fi commissioning uses Matter/BLE and its device-specific QR only; do not create a setup AP or captive portal.

Write all project documentation and source comments in English. User-facing conversation may follow the user's language. Preserve upstream license notices and attribution; do not translate or rewrite third-party vendor sources merely to change language.

The only supported hardware is ESP32-S3 / AtomS3 Lite + A131 (`atoms3_lite_a131`). XIAO is not supported, including as a bench profile. Never infer the board model from the ESP32-S3 chip identity alone. Preserve the pinned SDK/dependency contract. Use the repository build and test wrappers documented in `docs/BUILD.md`.

The product profile is `homekit_matter`: Matter/BLE Wi-Fi setup with permanent direct Matter endpoints for the drive lamp (`OnOff Light`, EP 1), garage door (`Closure` / `GarageDoor`, EP 2), and door position panel (`ClosurePanel` / `ClosureDimension`, EP 3), plus native Espressif HAP `GarageDoorOpener` as the Apple Home fallback. All control surfaces submit bounded intents to the sole HCP bus owner. Motion requires fresh valid drive feedback, is inserted only into a matching status poll, expires and is never retried automatically. Do not invent position or obstruction readings. Keep host tests, SDK builds, USB evidence, Wi-Fi/client tests and actual drive acceptance distinct in reports. Preserve Wi-Fi and HomeKit NVS data during ordinary firmware changes.

The setup flow is Clean flash -> Matter QR -> Wi-Fi -> native HomeKit QR. Matter remains commissioned after HomeKit pairing as the direct composite node (lamp + Matter 1.5 closure); do not tear it down automatically. External removal of the last Matter fabric clears the commissioned state and must let the UI reopen Matter setup without erasing Wi-Fi/HomeKit NVS. No captive portal, AP, HTTP or USB Wi-Fi credential provisioning is provided.
While unpaired, keep the HomeKit QR/setup code available without a time limit or physical-button permission. HomeKit code changes and unpairing are UI operations. Do not add a HomeKit button-hold or maintenance-window gesture. Three seconds only warn of a pending factory reset; five seconds perform it.

The stable ULP firmware checks for updates when the user selects its version.
Installation needs explicit confirmation of a signed offer. The ESP32 downloads
the app over HTTPS. The existing authenticated `POST /ota` serves LAN updates
and the initial transition from the public bootstrap to stable. Keep motion
inhibited during flash, reboot and probation, and retain neutral bus processing.
Preserve signature, newer-version, NVS and rollback checks. Reserve USB for
initial installation and recovery. Do not claim connected-drive timing
acceptance from host or disconnected tests.
