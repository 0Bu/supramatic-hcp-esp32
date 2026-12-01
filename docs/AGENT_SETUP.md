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

## Local-First Verification

Run all verification locally before pushing:

```sh
scripts/check-local.sh
```

`scripts/check-local.sh` executes in order:
1. `git diff --check`
2. Publication privacy and diff hygiene (`scripts/check-publication.py --index` + `pr_gate_lib.py --check-hygiene`)
3. Pinned component verification (`scripts/fetch-components.py --check`)
4. Contract tests (`scripts/run-contract-tests.sh`)
5. C++ formatting (`clang-format-18`, `scripts/run-format-check.sh`)
6. Host logic/mock tests (`scripts/run-mock-tests.sh`)
7. Runtime integration tests (`scripts/run-runtime-integration-tests.sh`)
8. Linux sanitizers (`scripts/run-sanitizer-tests.sh` directly on Linux, or via `scripts/idf-docker.sh` on macOS for ASan/UBSan/LSan)
9. Antigravity hook selftests (`tools/agent-hooks/selftest.sh`)
10. Pinned Docker SDK builds (`bus_only`, `homekit`, `homekit_matter`, and `scripts/ci-build-ulp-bridge.sh`; automatically enabled when firmware paths change, excluding `main/*.md` docs; override with `--firmware` or `--host-only`)

When the worktree is clean, `scripts/check-local.sh` writes a HEAD-SHA receipt to `<git-dir>/supramatic-local-checks.json` and prints the PR checklist for that exact commit.

## Lightweight PR Policy and Required Stamps

Pull requests do not run heavy Docker SDK builds or test suites in GitHub Actions:
- `.github/workflows/pr-policy.yml` (`gates`) checks out only the trusted base commit, inspects inert PR metadata, git history privacy (`scripts/check-publication.py`), and changed filenames from GitHub's API, and verifies the HEAD-SHA checkboxes in the PR body via `scripts/check-pr-metadata.py`.
- `.github/workflows/build.yml` skips its heavy jobs on `pull_request` (allowing the required aggregate `build` check to pass fast once `gates` approves), while running all mechanical gates (including `tools/agent-hooks/selftest.sh`), 3-profile SDK builds, and ULP bridge verification on `push` to `main` and `workflow_dispatch`.

Required PR body stamps for non-Renovate PRs (`- [x] ... @ <40-hex-head-sha>`):
- Always: `$local-checks`, `$project-review`
- Conditional: `$hcp-motion-audit` (when HCP bus, ULP, motion/position logic, HomeKit/Matter control adapters, `main/ota.cpp`, `main/provisioning.cpp`, or `main/www/ui.html` change)
- Conditional: `$heap-safety-review` (when `main/*.cpp`, `main/*.hpp`, diagnostic/MCP/OTA policy headers, `sdkconfig.defaults`, `profiles/`, `partitions.csv`, or `integrations/` change)

Canonical merge command (explicit authorization required):

```sh
gh pr merge <nr> --match-head-commit <40-hex-head-sha> --squash
```

## Safety Hooks

`.agents/hooks.json` enforces fail-closed guards without slowing down normal editing:
- **`pre-tool-guards`** (`PreToolUse`): blocks reading/copying `*.pem`, `*.key`, `*.p12`, raw NVS/coredump binaries, or `SUPRAMATIC_OTA_KEY`; blocks edits to `partitions.csv`; blocks `esptool erase_flash` and NVS-offset writes; blocks raw HTTP mutations to `/ota`, `/motion`, `/door-name`, `/unpair`, `/matter/*`, `/pairing-code`, and `POST /syslog`. Allows unchained `scripts/sign-ota.sh` and `scripts/deploy-ota.py` invocations as well as read-only `/status`, `/ota/status`, `/session`, `/syslog`, and `POST /mcp`.
- **`pr-gates`** (`PreToolUse` on `run_command`): verifies the local HEAD-SHA receipt before `git push`, verifies required PR stamps before `gh pr create`, and enforces `--match-head-commit <sha> --squash` on `gh pr merge`.
- **`cpp-format`** (`PostToolUse` on file edits): automatically runs `clang-format-18 -i` on edited `.cpp`/`.hpp`/`.h` files under `main/` and `test/`.

Verify all hooks and gate rules at any time with:

```sh
tools/agent-hooks/selftest.sh
```
