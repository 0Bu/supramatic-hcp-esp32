# Source attribution

`supramatic-hcp-esp32` is licensed under the [MIT License](../LICENSE).

- HCP2 wire register blocks, status/pause framing, and scan constants follow the
  documented HCP2 protocol and MIT-licensed RaHehl/esphome-hcpbridge at
  `f26138cc6c801f8f10d4e3684523689e1c79be1f`, with upstream credit to
  Gifford47/HCPBridgeMqtt ([MIT notice](../LICENSES/hcp-pause-MIT.txt)) and
  hkiam/HCPBridge (`6017cafad1298d3e7905bbf50d14c54f0824c66c`) for reference
  capture verification.
- Daikin Altherma ESP32 contributes MIT build, installer, network and button
  patterns. Revisions include `d984530e58b9be7209e68a123fc2e00c43b869ce`,
  `946db823cef2c987b5c6d065096c38ae27752151` and `9e20c1a`.
  [MIT notice](../LICENSES/daikin-MIT.txt).
- Same-author patterns from Tesla Key ESP32 (`930b6967b296dab8a08c72890eb4e9662344621a`,
  `8e1273a62cddbcc619082fa6e52bbaa01ca2bfc5`, `78423d3cb3fdadf50b0e3ac01428cbdc06a136d8`,
  `df71a13e`) and Daikin Altherma ESP32 (`0b68a8ddf80cf7442b49bebe729e89b085cefea2`,
  `0901d58e`) are relicensed under MIT by the sole author for SDK, test, supervision,
  web UI, Syslog (including save-time DNS/TCP preflight and non-blocking advisory TCP
  reachability probing), crash
  attribution, internal-RAM recovery, HTTP/OTA shedding, bounded background quiesce,
  and two-phase OTA validation headroom.
- HomeKit setup-code banlist rules in `main/logic/pairing_config.hpp` follow
  HomeSpan ([MIT notice](../LICENSES/HomeSpan-MIT.txt)).
- Pinned SDKs and managed components (`dependencies.lock*`, `esp-idf-toolchain.txt`,
  `esp-matter-toolchain.txt`): ESP-IDF and ESP-Matter/connectedhomeip (Apache-2.0),
  `espressif/mdns` ([Apache-2.0](../LICENSES/mDNS-Apache-2.0.txt)),
  `espressif/libsodium` ([ISC](../LICENSES/libsodium-ISC.txt)), `espressif/jsmn`,
  `espressif/json_generator`, `espressif/json_parser`, `espressif/cjson`,
  `espressif/esp_delta_ota`, `espressif/esp_encrypted_img`, and
  `espressif/esp_secure_cert_mgr`.
- `esp-homekit-sdk` and the adapter files under `integrations/esp_hap` use the
  [Espressif MIT License](../integrations/esp_hap/ESPRESSIF-LICENSE.txt) (for use
  on Espressif Systems products only).
- `qrcode-generator@2.0.4` ([MIT notice](../LICENSES/qrcode-generator-MIT.txt))
  and `esp-flasher-stub@2.2.0` ([Apache-2.0 OR MIT](../LICENSES/esp-flasher-stub-Apache-2.0-OR-MIT.txt))
  are bundled with upstream notices. The standalone browser flasher
  (`installer/esp-serial-flasher.mjs`) has no third-party JavaScript
  dependencies, uses the browser-native `CompressionStream('deflate')` API, and
  loads the unmodified official npm `package/stubs/esp32s3.json` alongside its
  [Apache-2.0](../installer/vendor/esp-flasher-stub-2.2.0.LICENSE-APACHE) and
  [MIT](../installer/vendor/esp-flasher-stub-2.2.0.LICENSE-MIT) notices,
  verified by `scripts/verify-vendored-stub.sh` (`--source` compares exact
  upstream npm tarball bytes against pinned SRI and SHA-256 digests).
