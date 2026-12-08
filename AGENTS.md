# supramatic-hcp-esp32

ESP-IDF 5.5.5 + ESP-Matter + native Espressif HAP 4.0 firmware for the HCP2 bus of a Hörmann SupraMatic 4 E/P.
Use **supramatic-hcp-esp32** as the project and product name. Write all project documentation, source comments, skills, tests, and PR prose in English; user-facing conversation may follow the user's language. Preserve upstream license notices and attribution; never translate or rewrite third-party vendor sources merely to change language.

## Fixed product and hardware contract

- **Hardware**: ESP32-S3 / AtomS3 Lite + A131 (`atoms3_lite_a131`) only. XIAO is not supported, including as a bench profile. Never infer the board model from the ESP32-S3 chip identity alone.
- **Pinned foundation**: Preserve `esp-idf-toolchain.txt`, `esp-matter-toolchain.txt`, `dependencies.lock.json`, `dependencies.lock.homekit`, `dependencies.lock.homekit_matter`, and `partitions.csv` (`nvs` at `0x9000/0x17000`, `otadata` at `0x20000/0x2000`, `phy_init` at `0x22000/0x1000`, `matter_nvs` at `0x30000/0x20000`, `factory_data` at `0x50000/0x10000`, `coredump` at `0x60000/0x20000`, `ota_0`/`ota_1` 3.5 MiB each). Preserve Wi-Fi, Matter, and HomeKit NVS during ordinary updates.
- **Profiles**: `homekit_matter` is the product profile (with ULP transport as the live HCP mode); `bus_only` and `homekit` are development profiles.
- **Onboarding and surfaces**: Clean flash -> Matter QR -> Wi-Fi -> native HomeKit QR. Wi-Fi commissioning uses Matter/BLE only; do not add a setup AP, captive portal, or HTTP/USB Wi-Fi credential form. Matter remains commissioned after HomeKit pairing as the permanent composite node for drive lamp (`OnOff Light`, EP 1), garage door (`Closure` / `GarageDoor`, EP 2), and door position panel (`ClosurePanel` / `ClosureDimension`, EP 3), with native HAP `GarageDoorOpener` as the Apple Home fallback. External removal of the last Matter fabric clears the commissioned state and must let the UI reopen Matter setup without erasing Wi-Fi/HomeKit NVS.
- **HomeKit and button rules**: While unpaired, keep the HomeKit QR/setup code available without a time limit or physical-button permission. HomeKit code changes and unpairing are UI operations; do not add a HomeKit button-hold or maintenance-window gesture. Holding the button for 3 seconds only warns of a pending factory reset; 5 seconds perform it.
- **Home-network UI (`http://supramatic-hcp-esp32.local/`)**: Provides status, HomeKit/Matter management, Syslog settings, percentage/door/light controls (`POST /motion`), and stable release version selection. Diagnostics are read-only via `POST /mcp` (`X-Setup-Token`, Host/Origin checks), `GET /ota/status`, `GET /debug/ulp*`, and optional RFC-5424 UDP Syslog.
- **Signed OTA**: Stable ULP firmware checks for updates when the user selects its version; installation requires explicit confirmation of a signed offer and downloads the app over HTTPS. The existing authenticated `POST /ota` serves LAN updates (via `scripts/deploy-ota.py`), the initial transition from the public bootstrap to stable, and authenticated LAN-only previous-slot return (`X-OTA-Rollback: previous-slot`, strictly matching the confirmed inactive slot's stable version and ELF SHA plus RSA-3072 signature). `POST /ota/stable/check` with `X-OTA-Stream-Probe: 1` performs an authenticated read-only HTTPS stream headroom probe without touching flash. Keep motion inhibited during upload, flash, reboot, and probation while neutral bus replies continue. Preserve signature, newer-version, ULP-contract, NVS, and rollback checks. Reserve USB for initial installation and recovery.

## Authorization and safety boundaries

- Treat analysis, review, audit, and triage requests as strictly **read-only**. Do not edit files, commit, push, open/edit PRs, merge, sign, flash, OTA, or contact live devices unless explicitly requested.
- An implementation request authorizes scoped repository edits and local verification (`scripts/check-local.sh`); it does **not** authorize commit, push, PR creation, merge, real-key signing, OTA upload, USB flash, or live device contact. When the user explicitly requests pushing, opening a PR, or releasing firmware-relevant changes, that request authorizes running the soft pre-push LAN OTA round-trip (`scripts/sign-ota.sh` + `scripts/deploy-ota.py ... --roundtrip` on the reachable board) before `git push` (with `POST /motion`, pairing changes, and NVS erase remaining strictly prohibited).
- **Physical actuation and destructive device actions require separate explicit user authorization**: never trigger door or lamp motion (`POST /motion`), pairing/unpairing (`/unpair`, `/matter/unpair`, `/matter/open`, `/pairing-code`), door-name/syslog changes, NVS erasure, or `esptool erase_flash` from a review, build, or triage task.
- Never read, print, copy, stage, or place in model context any private signing key (`*.pem`, `*.key`, `SUPRAMATIC_OTA_KEY`) or raw NVS/coredump binary. Only pass the key path to an unchained `scripts/sign-ota.sh` invocation when signing is explicitly authorized.
- Preserve existing dirty worktree changes unless provenance proves they belong to the current task.

## Motion, concurrency, and dual-stack heap invariants

- **Sole bus owner**: The HCP responder (ULP / Core 1 worker) owns the HCP2 bus; HomeKit, Matter, HTTP, and setup ownership stay on Core 0. All control surfaces submit bounded intents to the sole HCP owner.
- **Motion safety**: Motion requires fresh valid drive feedback, is inserted only into a matching status poll, expires, and is never retried automatically. Never reverse a travelling door at speed (opposing request stops it; 500 ms stop-lock, 1 s settle after stop). Never invent position or obstruction readings. Keep motion inhibited during OTA upload, flash and HTTPS stream probes, reboot, and probation while neutral bus replies continue.
- **Dual-stack memory**: In `homekit_matter`, native HAP and ESP-Matter coexist permanently without required PSRAM. The binding heap metric is internal `largest_free_block` (and both `esp_ota_end()` and deferred `esp_ota_set_boot_partition()` run under OTA quiesce after two consecutive samples >= 24 KiB free internal / 12 KiB largest contiguous block). Keep `/mcp` and `get_diagnostics` buffers static or chunked off the heap.

## Multi-agent operating model

- Use up to **3 concurrent subagents** for independent read-heavy exploration or focused reviews; assign disjoint paths when delegating work.
- The root agent owns requirements, write integration, conflict resolution, and final local verification.
- Keep reviewers (`hcp_motion_safety_reviewer`, `heap_safety_reviewer`, `doc_drift_checker`, `build_contract_reviewer`) strictly read-only. Never let an implementer self-certify high-risk changes.
- Serialize Docker builds (`idf-docker.sh`, `matter-docker.sh`), signing, USB/OTA device contact, and Git operations.

## Local-first verification and PR discipline

- Run `scripts/check-local.sh` before every push. It runs three tiers based on changed paths: Tier 1 always runs `git diff --check`, publication privacy (`--index` and unpushed `--history`) & conflict hygiene, pinned dependency auto-fetch/check, contract tests, and hook selftests; Tier 2 runs `clang-format-18`, host mock/runtime integration tests, and Linux sanitizers when host/UI/firmware code changes (or `--firmware`/`--full`), plus `bus_only`, `homekit`, and product `homekit_matter --transport ulp` builds on firmware changes; Tier 3 runs UART `homekit_matter` and `scripts/ci-build-ulp-bridge.sh` on version, ULP/OTA, profile, partition, toolchain/lock, or public OTA key changes (or `--full`). Pass `--host-only` to skip SDK builds.
- **Pre-push live OTA round-trip (soft rule for firmware changes)**: Before pushing, opening a PR, or releasing firmware-relevant changes whose ULP kernel binary is unchanged, sign the candidate `build/homekit_matter_ulp` image and run `python3 scripts/deploy-ota.py http://supramatic-hcp-esp32.local dist/ota/<unique-build> --roundtrip`. This proves forward LAN OTA (`baseline -> candidate`), diagnostics/HCP health, ULP qualification + authenticated HTTPS stream headroom (`X-OTA-Stream-Probe: 1`), and previous-slot rollback (`candidate -> baseline`) without burning extra patch numbers. Changes to the ULP kernel binary use the dedicated ULP migration flow instead.
- A clean `scripts/check-local.sh` run writes a HEAD-SHA receipt to `<git-dir>/supramatic-local-checks.json` and prints the PR checklist. Keep host tests, sanitizers, SDK builds, disposable signing, USB evidence, Wi-Fi/client tests, and actual connected-drive acceptance distinct in reports; never claim connected-drive timing acceptance from host or disconnected tests.
- **Lightweight PR CI**: PRs run `mechanical_gates` (privacy, contracts, selftests, formatting, host mocks, runtime integration tests, and sanitizers) in `build.yml`, plus metadata, history/publication hygiene, and same-repo SHA-bound stamp checks in `pr-policy.yml` (`gates`); fork PRs are exempt from internal SHA stamps. Heavy 3-profile Docker SDK builds and ULP bridge verification run locally via `scripts/check-local.sh` before push and in CI on `push` to `main` and `workflow_dispatch`.
- **PR stamps**: Every same-repo non-Renovate PR body must carry current 40-hex `HEAD` SHA checkboxes for `$local-checks` and `$project-review`, plus `$hcp-motion-audit` and `$heap-safety-review` when matching paths are touched.
- **Canonical merge**: Only merge when explicitly authorized, using the unchained squash form:
  `gh pr merge <nr> --match-head-commit <40-hex-sha> --squash`
  (no `--admin`, `--auto`, `--merge`, or `--rebase`).

## Antigravity layout and skills

This repository uses native Antigravity customizations under `.agents/` (`skills/`, `agents/`, `hooks.json`) backed by `tools/agent-hooks/` and documented in [docs/AGENT_SETUP.md](docs/AGENT_SETUP.md). Follow [main/AGENTS.md](main/AGENTS.md) and [main/logic/AGENTS.md](main/logic/AGENTS.md) when editing those directories.

| Skill / Record | Scope |
|---|---|
| `$project-review` | Required before PR creation/merge; independent diff, architecture, and doc-drift review |
| `$pr-hygiene` | Privacy (no real IPs/MACs/codes/keys) and English-only prose check |
| `$skill-audit` | Audit `AGENTS.md`, `.agents/`, `tools/agent-hooks/`, and `scripts/check-local.sh` |
| `$hcp-motion-audit` | Conditional PR/merge gate for HCP bus, motion/position logic, `POST /motion`, and OTA inhibit |
| `$heap-safety-review` | Conditional PR/merge gate (`heap_safety_reviewer`) for dual-stack heap, MCP/HTTP buffers, and OOM paths |
| `$ota` | Explicitly requested signed LAN OTA (`scripts/sign-ota.sh` + `scripts/deploy-ota.py`) |
| `$device-triage` | Read-only live diagnostics via `POST /mcp`, `/status`, `/ota/status`, `/debug/ulp*`, and Syslog |
| `$usb-flash` | Explicitly requested signed NVS-preserving USB bootstrap/recovery (`scripts/serve-installer.py`) |
