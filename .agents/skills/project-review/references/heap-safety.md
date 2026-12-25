# Dual-Stack Heap-Safety Checklist (`$heap-safety-review`)

Use for changes touching `main/*.cpp`, `main/*.hpp`, `main/logic/{mcp,ota_policy,diagnostic_*}.hpp`, `sdkconfig.defaults`, `profiles/*/sdkconfig.defaults`, `partitions.csv`, or `integrations/`.

Guard the ESP32-S3 dual-stack memory model (`homekit_matter` runs native HAP and ESP-Matter/CHIP permanently without required PSRAM):

- **Internal contiguous headroom**: The binding resource is internal `largest_free_block` (`esp_ota_end()` and deferred `esp_ota_set_boot_partition()` run under OTA quiesce after two consecutive samples >= 24 KiB free internal heap and 12 KiB largest contiguous block; OTA admission/probation enforce heap/stack reserves and shed non-OTA HTTP requests with `503`).
- **Static/chunked HTTP & MCP buffers**: `/mcp` (`main/mcp_server.cpp`, `main/logic/mcp.hpp`), `get_diagnostics` (`main/diagnostics.cpp`, `main/logic/diagnostic_report.hpp`), and `/status` (`main/provisioning.cpp`) must use static buffers or chunked streaming without unbounded heap growth and stay within the 14 KiB HTTP task stack.
- **Exception & OOM containment**: Check every C/SDK allocation and return value. Never let C++ exceptions escape across FreeRTOS, httpd, HAP, or CHIP C boundaries; return bounded `503` / JSON-RPC errors instead of aborting.
- **OTA streaming**: Ensure receive buffers and SHA state leave the stack before `esp_ota_end()`, and interrupted uploads or OOM errors never leave partial boot metadata.
- **NVS safety**: Commit and readback errors in `setup_store.cpp`, `syslog_store.cpp`, and `matter_store.cpp` must never erase partitions or trigger reboot loops.

Report prioritized findings with file, line, allocation/stack site, cause, impact, and remediation. Never claim runtime or hardware proof from static inspection.
