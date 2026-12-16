---
name: device-triage
description: >-
  Read-only live diagnosis of a reachable supramatic-hcp-esp32 board via its
  authenticated HTTP MCP endpoint, /status, /ota/status, /debug/ulp*, and Syslog.
---

# Device Triage (Read-Only)

Diagnose a reachable `supramatic-hcp-esp32` board without modifying firmware, NVS, pairing, door name, syslog settings, or triggering door/lamp motion.

## Steps

1. Confirm explicit user authorization before contacting a live device host.
2. Fetch a per-boot LAN session token (`GET http://<host>/session`) and query the read-only MCP endpoint (`POST http://<host>/mcp` with `X-Setup-Token: <token>` and `Content-Type: application/json`):
   - `tools/call` `get_door_state` — door state, `raw_state`, `position_200`, `light_valid`, `light_on`, `actuator_error`, `obstruction_detected`, `connected`, `contact_age_ms`.
   - `tools/call` `get_ota_status` — running partition `slot`, update phase, development mode, `update_blocked`, `pending_verify`, `boot_confirmed`, and last attempt.
   - `tools/call` `get_syslog_status` — collector host/port, active state, advisory `reachable` / `probe_reason` / `probe_error` result, sent/dropped packets, socket errors.
   - `tools/call` `get_diagnostics` — system info, heap/stack minima, HCP bus counters, UART/ULP `transport` stats, crash dump (`crash.build_match`), and redacted RAM log window.
3. Read-only HTTP diagnostics for fields outside MCP:
   - `GET http://<host>/status` for Wi-Fi RSSI, IP/lease, reconnect counters, `door.command_receipt`, and `door.light_revision` (`POST /motion` also returns top-level `door_revision`).
   - `GET http://<host>/ota/status` and `GET http://<host>/debug/ulp*` for ULP qualification and flash probe status.
4. If syslog forwarding to a local collector (such as VictoriaLogs via `mcp-logs`) is configured and available, cross-check earlier boots, crashes, Wi-Fi reconnects, `MEMORY_STAGE`, `BOOT_HEAP`, and `HCP_CMD` events.
5. Report facts with exact sources and timestamps; never claim absent evidence or trigger `POST /motion`.
