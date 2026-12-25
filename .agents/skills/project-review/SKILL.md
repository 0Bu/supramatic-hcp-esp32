---
name: project-review
description: >-
  Independent read-only review of the current diff against main for correctness,
  architecture, privacy/hygiene, doc drift, build contracts, $hcp-motion-audit,
  and $heap-safety-review. Use before PR creation or merge.
---

# Project Review

Perform an independent, strictly **read-only** review of the candidate head against `main`. Never edit files, commit, push, merge, sign, or contact a live device during this skill.

## Steps

1. Inspect the exact scope:
   - Run `git status -sb`, `git rev-parse HEAD`, and `git diff --stat main...HEAD` (plus working-tree diff if pre-commit).
   - Check required PR stamps via `python3 tools/agent-hooks/pr_gate_lib.py --classify`.
2. Run focused read-only checks (delegate independent reviews via the built-in `research` subagent with `git diff --stat main...HEAD`, exact changed paths, and the matching checklist under `./references/`):
   - Always check correctness, pure-logic placement (`main/logic/` + host/sanitizer coverage), English-only prose, and privacy (no private IPs outside RFC 5737, real MACs, pairing codes, credentials, keys, or conflict markers).
   - **Doc drift** (docs, `AGENTS.md`, `Makefile`, `main/www/ui.html`, routes): [references/doc-drift.md](./references/doc-drift.md)
   - **Build contracts** (`Makefile`, `CMakeLists.txt`, `profiles/`, `partitions.csv`, `scripts/`, `dependencies.lock*`, `.github/workflows/`): [references/build-contract.md](./references/build-contract.md)
   - **`$hcp-motion-audit`** (conditional gate when motion/HCP/ULP/adapter/UI paths change): [references/hcp-motion-safety.md](./references/hcp-motion-safety.md)
   - **`$heap-safety-review`** (conditional gate when dual-stack heap/MCP/OTA/sdkconfig/partitions paths change): [references/heap-safety.md](./references/heap-safety.md)
3. Verify evidence boundaries:
   - Confirm `make check` (`scripts/check-local.sh`) passed for the current `HEAD` SHA and that host, sanitizer, SDK build, ULP bridge, USB/client, and connected-drive evidence remain strictly separated.
4. Output verdict:
   - Report prioritized findings (`P1`/`P2`/`P3`) with file, line, cause, impact, and remediation.
   - Only when no `P1`/`P2` or material drift findings remain, emit the required SHA-bound PR stamps (`- [x] \`$<stamp>\` clean @ <40-hex-head-sha>`) for `$project-review` and any applicable conditional gates (`$hcp-motion-audit`, `$heap-safety-review`).
