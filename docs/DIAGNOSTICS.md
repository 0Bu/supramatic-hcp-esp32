# Diagnostics

| Interface | Data |
| --- | --- |
| `GET /status` | UI and observed drive state. Owner snapshots expire after 500 ms. |
| `GET /diagnostics` | HCP, network, storage, uptime, heap and watchdog. |
| `GET /ota/status` | Admission, progress, slot and probation. |
| `GET /debug/ulp*` | Retained owner, timing and qualification on ULP builds. |
| `POST /mcp` | Read-only JSON-RPC with `X-Setup-Token`. |

MCP tools are `get_diagnostics`, `get_door_state`, `get_syslog_status`
and `get_ota_status`. Send one request per POST.

Settings accepts a UDP Syslog IPv4 address and port. Use bounded, redacted
traces for startup, HCP and command diagnostics. `MEMORY_STAGE` shows boot
and session milestones. `BOOT_HEAP` shows early OTA reserve crossings.
USB logs can carry pairing QR payloads and should stay local.

The supervisor inhibits admission on faults. Controlled restart requires
healthy retained bus continuity, drained ownership and a restart budget.
[LED signals](LED.md) · [OTA recovery](OTA.md)
