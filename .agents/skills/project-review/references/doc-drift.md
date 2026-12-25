# Documentation-Drift Checklist

Use when docs, `AGENTS.md`, `Makefile`, UI (`main/www/ui.html`), HTTP/MCP routes, `partitions.csv`, `profiles/`, or `test/` contracts change.

Compare the diff against `AGENTS.md`, `README.md`, `docs/*.md`, `main/www/ui.html`, `partitions.csv`, `profiles/`, and `test/` contracts:

- **HTTP & MCP surfaces**: `/session`, `/status`, `/motion`, `/mcp`, `/ota`, `/ota/status`, `/ota/pause-probe`, `/ota/recover`, `/ota/stable/status`, `/ota/stable/check`, `/ota/stable/install`, `/syslog`, `/door-name`, `/pairing`, `/pairing-code`, `/unpair`, `/matter/pairing`, `/matter/open`, `/matter/unpair`, `/debug/ulp*`, and MCP tools (`get_diagnostics`, `get_door_state`, `get_syslog_status`, `get_ota_status`).
- **Product contract**: `atoms3_lite_a131` only (no XIAO), Matter/BLE-only Wi-Fi setup (no setup AP/captive portal), Matter EP1 `OnOff Light`, EP2 `Closure`/`GarageDoor`, EP3 `ClosurePanel`/`ClosureDimension`, native HAP `GarageDoorOpener` fallback, untimed unpaired HomeKit QR, 3 s warn / 5 s reset, Stable ULP HTTPS OTA + authenticated LAN `POST /ota` (`scripts/deploy-ota.py`).
- **Partitions & pins**: `nvs` `0x9000`, `otadata` `0x20000`, `phy_init` `0x22000`, `matter_nvs` `0x30000`, `factory_data` `0x50000`, `coredump` `0x60000`, `ota_0`/`ota_1` 3.5 MiB each; toolchain pins (`v5.5.5`).
- **Evidence & prose quality**: Keep host, sanitizer, SDK build, disposable signing, USB, LAN/OTA, and connected-drive evidence strictly separated; enforce English-only project prose and no stale mirrors or duplicated catalogs.
