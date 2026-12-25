# supramatic-hcp-esp32

ESP-IDF 5.5.5 + ESP-Matter + native Espressif HAP 4.0 firmware for the HCP2 bus of a Hörmann SupraMatic 4 E/P.
Use **supramatic-hcp-esp32** as the project and product name. Write all project documentation, source comments, skills, tests, and PR prose in English; user-facing conversation may follow the user's language. Preserve upstream license notices and attribution; never translate or rewrite third-party vendor sources merely to change language.

## Fixed product and hardware contract

- **Hardware**: ESP32-S3 / AtomS3 Lite + A131 (`atoms3_lite_a131`) only. XIAO is not supported, including as a bench profile. Never infer the board model from the ESP32-S3 chip identity alone.
- **Pinned foundation**: Preserve `esp-idf-toolchain.txt`, `esp-matter-toolchain.txt`, `dependencies.lock.json`, `dependencies.lock.homekit`, `dependencies.lock.homekit_matter`, and `partitions.csv` (`nvs` `0x9000/0x17000`, `otadata` `0x20000/0x2000`, `phy_init` `0x22000/0x1000`, `matter_nvs` `0x30000/0x20000`, `factory_data` `0x50000/0x10000`, `coredump` `0x60000/0x20000`, `ota_0`/`ota_1` 3.5 MiB each). Preserve Wi-Fi, Matter, and HomeKit NVS during ordinary updates.
- **Profiles & onboarding**: `homekit_matter` (with ULP transport live) is the product profile; `bus_only` and `homekit` are development profiles. Clean flash -> Matter QR -> Wi-Fi (Matter/BLE only; no setup AP, captive portal, or HTTP/USB Wi-Fi form) -> native HomeKit QR. Matter remains commissioned after HomeKit pairing as the permanent composite node (`OnOff Light` EP 1, `Closure`/`GarageDoor` EP 2, `ClosurePanel`/`ClosureDimension` EP 3), with native HAP `GarageDoorOpener` as Apple Home fallback. External removal of the last Matter fabric clears the commissioned state without erasing Wi-Fi/HomeKit NVS. Keep unpaired HomeKit QR untimed; code rotation/unpairing are UI operations (no button-hold gate; 3 s button hold warns, 5 s performs factory reset).
- **UI & diagnostics**: `http://supramatic-hcp-esp32.local/` serves status, HomeKit/Matter/Syslog management, door/light controls (`POST /motion`), and stable release selection. Read-only diagnostics use `POST /mcp` (`X-Setup-Token`, Host/Origin checks), `GET /ota/status`, `GET /debug/ulp*`, and optional RFC-5424 UDP Syslog.
- **Signed OTA**: Stable ULP firmware checks/installs signed HTTPS offers on user selection. Authenticated `POST /ota` serves LAN updates (`scripts/deploy-ota.py`), bootstrap-to-stable transitions, and LAN-only previous-slot rollback (`X-OTA-Rollback: previous-slot`). `POST /ota/stable/check` with `X-OTA-Stream-Probe: 1` performs an authenticated read-only HTTPS stream headroom probe. Preserve signature, newer-version, ULP-contract, NVS, and rollback checks; reserve USB for initial installation and recovery.

## Authorization and safety boundaries

- Treat analysis, review, audit, and triage requests as strictly **read-only**. Do not edit files, commit, push, open/edit PRs, merge, sign, flash, OTA, or contact live devices unless explicitly requested.
- An implementation request authorizes scoped repository edits and local verification (`make check` / `scripts/check-local.sh`); it does **not** authorize commit, push, PR creation, merge, real-key signing, OTA upload, USB flash, or live device contact. When the user explicitly requests pushing, opening a PR, or releasing firmware-relevant changes, that authorizes the soft pre-push LAN OTA round-trip (`scripts/sign-ota.sh` + `scripts/deploy-ota.py ... --roundtrip`) before `git push` (with `POST /motion`, pairing changes, and NVS erase remaining prohibited).
- **Physical actuation and destructive device actions require separate explicit authorization**: never trigger door/lamp motion (`POST /motion`), pairing/unpairing, door-name/syslog edits, NVS erasure, or `esptool erase_flash` from a review, build, or triage task.
- Never read, print, copy, stage, or place in model context any private signing key (`*.pem`, `*.key`, `OTA_SIGNING_KEY_FILE`, `SUPRAMATIC_OTA_KEY`) or raw NVS/coredump binary. Only pass `"$OTA_SIGNING_KEY_FILE"` by path to an unchained `scripts/sign-ota.sh` invocation when signing is explicitly authorized.
- Preserve existing dirty worktree changes unless provenance proves they belong to the current task.

## Motion, concurrency, and dual-stack heap invariants

- **Sole bus owner**: The HCP responder (ULP / Core 1 worker) owns the HCP2 bus; HomeKit, Matter, HTTP, and setup stay on Core 0 and submit bounded intents only.
- **Motion safety**: Motion requires fresh valid drive feedback, inserts only into matching status polls, expires cleanly, and never retries automatically. Never reverse a travelling door at speed (opposing request stops it; 500 ms stop-lock, 1 s settle after stop). Never invent position or obstruction readings. Keep motion inhibited during OTA upload, flash/HTTPS probes, reboot, and probation while neutral bus replies continue.
- **Dual-stack memory**: In `homekit_matter`, native HAP and ESP-Matter coexist without required PSRAM. The binding metric is internal `largest_free_block` (`esp_ota_end()` and deferred `esp_ota_set_boot_partition()` run under OTA quiesce after two consecutive samples >= 24 KiB free internal / 12 KiB largest contiguous block). Keep `/mcp` and `get_diagnostics` buffers static or chunked off the heap.

## Local commands (`Makefile` facade) and PR workflow

Prefer `make` for ordinary local tests, formatting, hooks, and pinned container builds (`make help` lists all targets; `docs/AGENT_SETUP.md` covers hooks and tiers):

- `make check` — tiered local pre-push gate (`scripts/check-local.sh`, auto Tier 1/2/3 by diff; writes HEAD receipt and prints PR checklist; variants: `make check-host`, `make check-firmware`, `make check-full`)
- `make test` — fast host suite (`test-contracts`, `test-hooks`, `test-mock`, `test-runtime`; narrow with `make test-runtime SUITE=ota` or `make test-ui`; real browser: `make test-browser`)
- `make test-sanitizers` — Linux ASan/UBSan/LSan in pinned ESP-IDF Docker (optional `SUITE=ota`)
- `make format-check` / `make format` — `clang-format-18` check / in-place formatting on first-party C/C++
- `make build` / `make build-dev` / `make build-all` — product ULP (`homekit_matter --transport ulp`), dev (`bus_only`, `homekit`), or all profiles (serialize Docker runs)
- `make hooks` — activate repository `.githooks/` (`pre-commit`, `commit-msg`, `pre-push`)

Security-sensitive and live-device commands stay outside `Makefile` so hooks and approvals remain explicit and unchained:

- Sign: `scripts/sign-ota.sh "$OTA_SIGNING_KEY_FILE" dist/ota/<unique-build> --profile homekit_matter --build-dir build/homekit_matter_ulp`
- LAN OTA / round-trip: `python3 scripts/deploy-ota.py http://<host> dist/ota/<unique-build> [--check | --roundtrip]`
- Canonical merge (explicit authorization only): `gh pr merge <nr> --match-head-commit <40-hex-sha> --squash` (no `--admin`, `--auto`, `--merge`, or `--rebase`)

- **PR discipline**: PRs run lightweight `mechanical_gates` in `build.yml` plus metadata/privacy/SHA-stamp checks in `pr-policy.yml`; full SDK and ULP bridge builds run locally (`make check`) and on `push` to `main`. Same-repo non-Renovate PR bodies carry current 40-hex `HEAD` SHA checkboxes for `$local-checks` and `$project-review` (plus `$hcp-motion-audit` and `$heap-safety-review` when matching paths change; use `research` subagents with `.agents/skills/project-review/references/` for independent read-only reviews).
- **Evidence separation**: Keep host tests, sanitizers, SDK builds, disposable signing, USB evidence, LAN/OTA tests, and connected-drive acceptance strictly distinct in reports.

## Antigravity layout and skills

Native Antigravity customizations live under `.agents/` (`skills/`, `hooks.json`) backed by `tools/agent-hooks/` and documented in [docs/AGENT_SETUP.md](docs/AGENT_SETUP.md). Follow [main/AGENTS.md](main/AGENTS.md) and [main/logic/AGENTS.md](main/logic/AGENTS.md) when editing firmware or pure logic.

| Skill | Scope |
|---|---|
| `$project-review` | Independent read-only diff, hygiene, doc-drift, build-contract, `$hcp-motion-audit`, and `$heap-safety-review` (with checklists in `references/`) |
| `$ota` | Signed LAN OTA build, verification, and `scripts/deploy-ota.py` deploy / pre-push round-trip |
| `$device-triage` | Read-only live diagnostics via `POST /mcp`, `/status`, `/ota/status`, `/debug/ulp*`, and Syslog |
| `$usb-flash` | Explicitly requested signed NVS-preserving USB bootstrap/recovery (`scripts/serve-installer.py`) |
