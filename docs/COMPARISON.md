# HCP2 feature comparison

Both projects emulate a Hörmann UAP1 accessory over RS485.

| Feature | supramatic-hcp-esp32 | ESPHome `hoermann_hcp` |
| --- | --- | --- |
| Integration | Native HomeKit garage door (Apple Home fallback) and permanent direct Matter lamp + Matter 1.5 closure (`GarageDoor` on EP 2, `ClosurePanel`/`ClosureDimension` on EP 3). | ESPHome cover and optional entities, available in Home Assistant via the ESPHome API. |
| Hardware and drives | AtomS3 Lite + A131. Connected-drive evidence is specific to SupraMatic E4 B1. | UART/RS485 adapter. ESPHome lists SupraMatic E/P and ProMatic Series 4 as expected to work. |
| Door travel | Open and close in HomeKit. Open, close, stop, observed position and single-pass percentage positioning via the LAN UI drag gesture and Matter 1.5 `ClosureDimension` (percentage stop timing pending connected E4 B1 acceptance). | Open, close, stop, percentage targets and dedicated vent and half-open buttons. Intermediate targets use position feedback to stop the drive. |
| Drive lamp | On/off through Matter and the LAN UI, using the reported lamp state. | Optional on/off light that follows the reported lamp state. |
| Setup | Web Installer, Matter/BLE QR for Wi-Fi and lamp, then HomeKit QR for the door. | YAML for the UART, Modbus hub and selected entities. |
| Diagnostics | LAN dashboard and APIs for HCP status, command receipts and a redacted support report. | Optional connectivity, actuator error, detailed door state, motor serial number and motor firmware version. |
| Restart and OTA | The LAN UI offers signed stable updates. The retained ULP responder sends neutral replies through qualified restarts and probation while motion stays inhibited. | ESPHome warns that restarting the device, including for OTA, can leave the drive unresponsive until it is power-cycled. |

Connected ULP OTA and Apple Home door and lamp control were verified on the
reference E4 B1 installation with `0.7.44-dev`. [Validation](VALIDATION.md)

ESPHome behavior follows the official component documentation and the tagged
implementation. [Hörmann Cover](https://esphome.io/components/cover/hoermann_hcp/)
· [Native API](https://esphome.io/components/api/)
· [Position control in 2026.11.1](https://github.com/esphome/esphome/blob/2026.11.1/esphome/components/hoermann_hcp/hoermann_hcp.cpp#L636-L650)
