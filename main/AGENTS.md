# Firmware implementation (`main/`)

Apply the repository policy in `../AGENTS.md` and the architectural contracts in `docs/`.

- **Core ownership**: Keep the HCP RTU/UAP1 responder (Core 1 / ULP resident core) as sole bus owner; HomeKit, Matter, HTTP, syslog, and setup ownership stay on Core 0. Communicate via bounded POD snapshots and explicit command intents; never insert motion directly from HTTP, HAP, or CHIP callbacks.
- **Memory and dual-stack reserves**: In `homekit_matter`, internal `largest_free_block` is the binding limit (both `esp_ota_end()` and deferred `esp_ota_set_boot_partition()` run under OTA quiesce after two consecutive samples >= 24 KiB free internal heap and 12 KiB largest contiguous block). Keep `/mcp` and `/diagnostics` buffers static or chunked off the heap (`mcp_server.cpp`, `diagnostics.cpp`). Avoid repeated heap churn or large stack temporaries on the 14 KiB HTTP task stack.
- **Exception and OOM containment**: Check every allocation and C/SDK return value. Never allow C++ exceptions to escape across FreeRTOS, httpd, HAP, or CHIP C boundaries. Return bounded HTTP `503` / JSON-RPC errors rather than partial success or reboot loops.
- **NVS and ULP safety**: Commit and read back configuration blobs atomically (`setup_store.cpp`, `syslog_store.cpp`, `matter_store.cpp`). Never erase a partition on read or CRC error; only the 5-second physical reset clears stores. Preserve ULP resident ABI and `ulp_contract_sha256` checks.
- **Security and motion guards**: Preserve `X-Setup-Token`, Host, and Origin validation on `POST /mcp`, `POST /ota`, `POST /motion`, `/syslog`, `/door-name`, and management routes. Keep motion inhibited during OTA upload, flash probes, reboot, and probation while continuing neutral HCP replies.
- **Pure logic extraction**: Place hardware-free state machines, decoders, parsers, and policy decisions in `main/logic/` rather than mixing them into IDF/HAP/CHIP adapters.
