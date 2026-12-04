# supramatic-hcp-esp32

Hörmann HCP2 bridge for **[AtomS3 Lite](https://shop.m5stack.com/products/atoms3-lite-esp32s3-dev-kit) + [Atomic RS485 Base A131](https://shop.m5stack.com/products/atomic-rs485-base)**. Matter handles BLE Wi-Fi setup and exposes the drive lamp and a Matter 1.5 garage door for controllers such as Home Assistant 2026.12+. Because Apple Home does not yet support Matter 1.5 closures, a native HomeKit `GarageDoorOpener` is included as a fallback.

## Setup

1. Flash via the [Web Installer](https://0bu.github.io/supramatic-hcp-esp32/)
2. Scan the **Matter QR**: Wi-Fi and Matter
3. Scan the **HomeKit QR**: Apple Home fallback
4. Connect to the HCP2 bus, check [wiring](docs/BOARDS.md)
5. Open `http://supramatic-hcp-esp32.local/`

## Safety

- **Moving garage door hazard**: Automated or remote door actuation can cause personal injury or property damage. Keep the door in visual range during setup and testing, and ensure safety edges and photocells are functioning properly.
- **Electrical wiring**: Disconnect drive mains power before changing RS-485 wiring. The HCP bus supply (~25 V) exceeds the A131 6–24 V input range; verify polarity and power isolation per [docs/BOARDS.md](docs/BOARDS.md).

## Documentation

[Setup](docs/PROVISIONING.md) · [Build](docs/BUILD.md) · [Agent setup](docs/AGENT_SETUP.md) · [Diagnostics](docs/DIAGNOSTICS.md) · [OTA](docs/OTA.md) · [ULP OTA](docs/ULP_KERNEL_OTA.md) · [LED](docs/LED.md) · [HCP2](docs/HCP2.md) · [Validation](docs/VALIDATION.md) · [ESPHome comparison](docs/COMPARISON.md)

## Contributing & Security

[Contributing](CONTRIBUTING.md) · [Security](SECURITY.md) · [Publishing](docs/PUBLISHING.md)

## License & Disclaimer

[MIT](LICENSE) · [Attribution](docs/REUSE.md)

This is an independent open-source project and is not affiliated with, endorsed by, or supported by Hörmann. *Hörmann*, *SupraMatic*, *Apple HomeKit*, and *Matter* are trademarks of their respective owners. Software is provided under the [MIT License](LICENSE) without warranty; the bundled Espressif HAP component (`esp-homekit-sdk`) is subject to the [Espressif MIT License](integrations/esp_hap/ESPRESSIF-LICENSE.txt) for use on Espressif Systems products only.
