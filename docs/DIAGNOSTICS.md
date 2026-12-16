# Diagnostics

| Interface | Data |
| --- | --- |
| `GET /status` | UI and observed drive state. Owner snapshots expire after 500 ms. |
| `GET /ota/status` | Admission, progress, slot, version, board, running ELF SHA and probation. |
| `GET /debug/ulp*` | Retained owner, timing and qualification on ULP builds. |
| `POST /mcp` | Read-only JSON-RPC with `X-Setup-Token`. |

MCP tools are `get_diagnostics`, `get_door_state`, `get_syslog_status`
and `get_ota_status`. Send one request per POST. Diagnostics are accessed via
`POST /mcp` (`get_diagnostics`) and UDP Syslog.

In `GET /status`, `door.age_ms` gives the age of the oldest reported drive
measurement, including time spent in the owner snapshots. When no drive field
is available, it gives the age of the last known bus contact, or `null` if
there is none. The dashboard adds the time elapsed since it requested the
status. Door and lamp controls expire when the combined age exceeds two seconds.

A LAN door request returns `door_revision`. Its current `command_receipt`
reports staged intent and observed fresh HCP feedback for that revision.
The dashboard follows an open or close request for up to 50 seconds. When the
drive reports the outcome, the dashboard shows it for eight seconds. After
a brief read failure or a switch back to the tab, it checks for the same
receipt in the same device session. Returning to the tab requires a new
status read. A new boot session also requires a new operator gesture.
Another controller may have caused the observed state.

`crash.build_match` assigns a stored crash to the running ELF when its full
digest matches. Use `scripts/symbolize-crash.py` with the saved `get_diagnostics`
report and that exact ELF in the pinned SDK.

Settings accepts a UDP Syslog IPv4 address or DNS hostname and port. When saving
a non-empty target, the HTTP handler runs a bounded preflight check (up to 2 s
DNS resolution and 800 ms non-blocking TCP `connect()`, no ARP or ICMP ping)
and rejects unreachable or unresolved destinations without modifying NVS; an empty
field disables Syslog immediately. At runtime, hostnames are resolved
non-blockingly to IPv4 (`resolving` / `dns_error` states), and an advisory
non-blocking TCP `connect()` probe (800 ms timeout, 60 s positive hold, 10 s
retry) tracks host/port reachability (`reachable`, `probe_reason`, and
`probe_error` in `GET /syslog` and MCP `get_syslog_status`; UI `UDP · no reply` /
cause labels) without delaying or suppressing UDP log forwarding. Use bounded,
redacted traces for startup, HCP and command diagnostics. `MEMORY_STAGE`
shows boot and session milestones. `BOOT_HEAP` shows early OTA reserve crossings.
`HCP_FEEDBACK_DROP` and `HCP_FEEDBACK_ANOMALY` record bounded raw register
snapshots when live bus feedback loses validity, reports an unrecognized
state/position, or uses an unexpected register count. The count is the
quantity in the validated broadcast. The raw snapshot keeps the first nine
registers and zero-pads shorter frames. Missing register 1 or 2 is shown as
`na` in the corresponding named log field. The MCP report includes
`last_broadcast.register_count` alongside the available register prefix.
Older retained ULP kernels capped the count at nine. With those kernels a
reported nine means nine or more registers until a kernel migration.
USB logs can carry pairing QR payloads and should stay local.

The supervisor inhibits admission on faults. Controlled restart requires a
confirmed boot slot, healthy live retained bus continuity with a stationary
drive and idle or terminal OTA state, drained ownership and a restart budget,
without requiring or altering OTA upload qualification proofs.
[LED signals](LED.md) · [OTA recovery](OTA.md)
