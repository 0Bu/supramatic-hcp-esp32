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

The LAN dashboard previews a support report with an explicit field list.
It omits pairing data, network identifiers, raw logs and door activity.

A LAN door request returns `door_revision`. Its current `command_receipt`
reports staged intent and observed fresh HCP feedback for that revision.
Another controller may have caused the observed state.

`crash.build_match` assigns a stored crash to the running ELF when its full
digest matches. Use `scripts/symbolize-crash.py` with the saved diagnostics
and that exact ELF in the pinned SDK. `monitoring.heap.history` stores
five-minute heap minima for the current boot.

Settings accepts a UDP Syslog IPv4 address and port. Use bounded, redacted
traces for startup, HCP and command diagnostics. `MEMORY_STAGE` shows boot
and session milestones. `BOOT_HEAP` shows early OTA reserve crossings.
USB logs can carry pairing QR payloads and should stay local.

The supervisor inhibits admission on faults. Controlled restart requires
healthy retained bus continuity, drained ownership and a restart budget.
[LED signals](LED.md) · [OTA recovery](OTA.md)
