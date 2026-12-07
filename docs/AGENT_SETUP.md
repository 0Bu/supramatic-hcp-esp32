# Antigravity Agent Setup and Local-First Workflow

`supramatic-hcp-esp32` uses native **Antigravity** customizations with a local-first verification workflow. There are no Codex or Claude adapters in this repository.

## Canonical Layout

| Purpose | Path |
|---|---|
| Repository policy | `AGENTS.md`, `main/AGENTS.md`, `main/logic/AGENTS.md` |
| Reusable skills | `.agents/skills/<name>/SKILL.md` |
| Read-only reviewers | `.agents/agents/*.md` |
| Lifecycle hooks | `.agents/hooks.json` -> `tools/agent-hooks/agent_hook.py` |
| Shared PR & hygiene logic | `tools/agent-hooks/pr_gate_lib.py` |
| Hook selftests | `tools/agent-hooks/selftest.sh` |
| Unified local gate | `scripts/check-local.sh` |
| Signed LAN OTA client | `scripts/deploy-ota.py` |
| ULP migration trial client | `scripts/ulp-migration.py` |

## Local-First Verification

Run all verification locally before pushing:

```sh
scripts/check-local.sh
```

`scripts/check-local.sh` uses three automatic tiers based on changed paths (override with `--host-only`, `--firmware`, or `--full`):
1. **Tier 1 (always)**:
   - `git diff --check`
   - Publication privacy (`scripts/check-publication.py --index` plus `--history HEAD --exclude origin/main` when commits exist ahead of base) and merge-conflict scan (`pr_gate_lib.py --check-hygiene`)
   - Pinned component verification (`scripts/fetch-components.py --check`, auto-fetching into `.cache/vendor` when missing)
   - Contract tests (`scripts/run-contract-tests.sh`)
   - Antigravity hook selftests (`tools/agent-hooks/selftest.sh`)
2. **Tier 2 (automatic on host C++/JS/UI or firmware changes, or with `--firmware` / `--full`)**:
   - C++ formatting (`clang-format-18`, `scripts/run-format-check.sh`)
   - Host logic/mock tests (`scripts/run-mock-tests.sh`)
   - Runtime integration tests (`scripts/run-runtime-integration-tests.sh`)
   - Linux sanitizers (`scripts/run-sanitizer-tests.sh` directly on Linux, or via `scripts/idf-docker.sh` on macOS for ASan/UBSan/LSan)
   - On firmware changes (unless `--host-only`, or forced with `--firmware`/`--full`): pinned Docker SDK builds for `bus_only`, `homekit`, and product `homekit_matter --transport ulp` (leaving `build/homekit_matter_ulp` ready for `$ota`)
3. **Tier 3 (automatic on `version.txt`, ULP/OTA/profile/partition/toolchain/lock/patch/public-OTA-key changes, or with `--full`, unless `--host-only`)**:
   - UART `homekit_matter` SDK build and resident bridge qualification (`scripts/ci-build-ulp-bridge.sh`)

When the worktree is clean, `scripts/check-local.sh` writes a HEAD-SHA receipt to `<git-dir>/supramatic-local-checks.json` and prints the PR checklist for that exact commit.

For firmware-relevant changes with an unchanged ULP kernel, the repository also follows a soft pre-push live OTA round-trip rule (documented in `AGENTS.md` and `.agents/skills/ota/SKILL.md`, without a hard `pr-gates` push block or PR-policy stamp): before `git push` or PR creation, run `scripts/deploy-ota.py http://supramatic-hcp-esp32.local dist/ota/<unique-build> --roundtrip` to verify forward LAN OTA, candidate ULP qualification, `POST /ota/stable/check` with `X-OTA-Stream-Probe: 1`, and previous-slot rollback back to the running baseline.

## Lightweight PR Policy and Required Stamps

Pull requests do not run heavy Docker SDK firmware builds in GitHub Actions:
- `.github/workflows/pr-policy.yml` (`gates`) checks out only the trusted base commit, inspects inert PR metadata, git history privacy (`scripts/check-publication.py`), and changed filenames from GitHub's API, and verifies the HEAD-SHA checkboxes in same-repo PR bodies via `scripts/check-pr-metadata.py` (external fork PRs and Renovate maintenance PRs are exempt from maintainer SHA stamps).
- `.github/workflows/build.yml` runs `mechanical_gates` (publication privacy, contracts, `tools/agent-hooks/selftest.sh`, formatting, host mocks, runtime integration tests, and sanitizers) on all `pull_request`, `push` to `main`, and `workflow_dispatch` events, while running the 3-profile Docker SDK builds and ULP bridge verification on `push` to `main` and `workflow_dispatch`.

Required PR body stamps for non-Renovate PRs (`- [x] ... @ <40-hex-head-sha>`):
- Always: `$local-checks`, `$project-review`
- Conditional: `$hcp-motion-audit` (when HCP bus, ULP, motion/position logic, HomeKit/Matter control adapters, `main/ota.cpp`, `main/provisioning.cpp`, or `main/www/ui.html` change)
- Conditional: `$heap-safety-review` (when `main/*.cpp`, `main/*.hpp`, `main/logic/{mcp,ota_policy,diagnostic_*}.hpp`, `sdkconfig.defaults`, `profiles/*/sdkconfig.defaults`, `partitions.csv`, or `integrations/` change)

Canonical merge command (explicit authorization required):

```sh
gh pr merge <nr> --match-head-commit <40-hex-head-sha> --squash
```

## Safety Hooks

`.agents/hooks.json` enforces fail-closed guards without slowing down normal editing:
- **`pre-tool-guards`** (`PreToolUse`): blocks reading/copying `*.pem`, `*.key`, `*.p12`, raw NVS/coredump binaries, or `SUPRAMATIC_OTA_KEY`; blocks edits to `partitions.csv`; blocks `esptool erase_flash` and NVS-offset writes; blocks raw HTTP mutations to `/ota`, `/motion`, `/door-name`, `/unpair`, `/matter/*`, `/pairing-code`, `POST /syslog`, and `POST /debug/ulp/{restart,flash,migration}`. Allows unchained `scripts/sign-ota.sh`, `scripts/deploy-ota.py`, and `scripts/ulp-migration.py` invocations as well as read-only `/status`, `/ota/status`, `/ota/stable/status`, `/debug/ulp*`, `/session`, `/syslog`, and `POST /mcp`.
- **`pr-gates`** (`PreToolUse` on `run_command`): verifies the local HEAD-SHA receipt (including sanitizer, firmware, and ULP-bridge tier requirements) before `git push`, verifies required PR stamps before `gh pr create`, allows read-only `gh api` GET queries (including `| jq` pipes) while blocking mutating/GraphQL API calls, and enforces `--match-head-commit <sha> --squash` on `gh pr merge`.
- **`cpp-format`** (`PostToolUse` on file edits): automatically runs `clang-format-18 -i` on edited `.cpp`/`.hpp`/`.h`/`.c` files under `main/`, `test/`, and `spikes/{ulp-hcp,hcp-startup-capture,hcp-reference-capture}/main`.

Verify all hooks and gate rules at any time with:

```sh
tools/agent-hooks/selftest.sh
```
