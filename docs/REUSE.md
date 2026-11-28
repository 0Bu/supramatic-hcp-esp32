# Source attribution

- ESPHome HCP C++ under GPLv3 supplies protocol/state references at
  `fd902a646ac2b0cfa5650edc1b2d16740135f009` and lamp toggle behavior at
  `6c634e8594c207a974e943e83c4cf2699d8638f5`. See `main/logic/hcp_uap1.hpp`
  and `main/logic/garage_commands.hpp`.
- The HCP pause exchange follows RaHehl/esphome-hcpbridge at
  `f26138cc6c801f8f10d4e3684523689e1c79be1f`, with upstream credit to
  Gifford47/HCPBridgeMqtt. [MIT notice](../LICENSES/hcp-pause-MIT.txt).
- Daikin Altherma ESP32 contributes MIT build, installer, network and button
  patterns. Revisions include `d984530e58b9be7209e68a123fc2e00c43b869ce`,
  `946db823cef2c987b5c6d065096c38ae27752151` and `9e20c1a`.
  [MIT notice](../LICENSES/daikin-MIT.txt).
- Tesla Key ESP32 contributes AGPL-3.0 SDK, tests, supervision, web UI, Syslog
  and repository guard patterns. Revisions include `930b6967b296dab8a08c72890eb4e9662344621a`
  and `8e1273a62cddbcc619082fa6e52bbaa01ca2bfc5`.
- Support reporting and crash attribution draw on Daikin Altherma ESP32
  `0b68a8ddf80cf7442b49bebe729e89b085cefea2`. Heap history and command
  observations draw on Tesla Key ESP32 `78423d3cb3fdadf50b0e3ac01428cbdc06a136d8`.
- Internal-RAM recovery (`ESP_WIFI_IRAM_OPT=n`, `ESP_WIFI_RX_IRAM_OPT=n`, BLE
  commissioning pool bounds, `MDNS_ACTION_QUEUE_LEN=8`, `MBEDTLS_DYNAMIC_BUFFER`),
  HTTP heap/OTA shedding, bounded background quiesce, and two-phase OTA
  validation headroom adapt patterns from Tesla Key ESP32 and Daikin Altherma
  ESP32.
- Espressif HAP and managed dependencies are pinned in `dependencies.lock*`.
  SDK adapters and their license are under `integrations/esp_hap`.
- `qrcode-generator@2.0.4` and `esptool-js@0.7.1` are bundled with upstream
  notices. The esptool-js bundle is the unmodified npm `package/bundle.js`
  with [pinned archive integrity](../installer/vendor/esptool-js-0.7.1.LICENSE)
  and [pako and atob-lite notices](../installer/vendor/esptool-js-0.7.1.THIRD-PARTY-NOTICES.txt).
