# supramatic-hcp-esp32

Hörmann HCP2 bridge for **[AtomS3 Lite](https://shop.m5stack.com/products/atoms3-lite-esp32s3-dev-kit) + [Atomic RS485 Base A131](https://shop.m5stack.com/products/atomic-rs485-base)**. Native HomeKit controls the garage door. A permanent Matter OnOff endpoint controls the drive lamp.

## Setup with the Web Installer

1. Check the [wiring and supply limits](docs/BOARDS.md). Keep the drive powered off and connect the AtomS3 Lite by USB.
2. Open the [Web Installer on GitHub Pages](https://0bu.github.io/supramatic-hcp-esp32/) in Chrome or Edge. Select **Connect** and the board's USB port.
3. Select **Clean flash** for initial installation. It erases device configuration. **Flash** preserves existing Wi-Fi, Matter and HomeKit settings on a matching installation.
4. Scan the installer's **Matter** QR code to join Wi-Fi and add the lamp. Then scan the **HomeKit** QR code to add the door.

Open `http://supramatic-hcp-esp32.local/` on the device's LAN. [Setup details](docs/PROVISIONING.md) · [Local build](docs/BUILD.md)

[Diagnostics](docs/DIAGNOSTICS.md) · [Signed OTA](docs/OTA.md) · [HCP2](docs/HCP2.md) · [Validation](docs/VALIDATION.md) · [ESPHome comparison](docs/COMPARISON.md)

[AGPL-3.0](LICENSE) · [Third-party attribution](docs/REUSE.md) · [Publishing](docs/PUBLISHING.md)
