---
name: project-review
description: >-
  Independent read-only review of the current diff against main for correctness,
  architecture, security, documentation drift, and hygiene. Use before PR creation or merge.
---

# Project Review

Perform an independent, strictly **read-only** review of the candidate head against `main`. Never edit files, commit, push, merge, sign, or contact a live device during this skill.

## Steps

1. Inspect the exact scope:
   - Run `git status -sb`, `git rev-parse HEAD`, and `git diff --stat main...HEAD` (plus any staged/unstaged changes if pre-commit).
2. Check correctness, contracts, and documentation drift:
   - When delegating to read-only reviewers (`tools: [read_file]`), always pass the `git diff --stat main...HEAD` output, exact changed file paths, and key line ranges so they inspect targets directly instead of scanning the repository.
   - Delegate or inspect with `doc_drift_checker` when docs, UI (`main/www/ui.html`), HTTP/MCP routes, or `AGENTS.md` changed.
   - Delegate or inspect with `build_contract_reviewer` when `CMakeLists.txt`, `profiles/`, `partitions.csv`, `scripts/`, `dependencies.lock*`, or `.github/workflows/` changed.
   - Verify pure decisions stay in `main/logic/` with host test + sanitizer coverage.
   - Verify privacy and English-only prose (`$pr-hygiene` rules).
3. Verify evidence boundaries:
   - Confirm `scripts/check-local.sh` passed for the current `HEAD` SHA and that host, sanitizer, SDK build, ULP bridge, USB/client, and connected-drive evidence are reported separately.
4. Output verdict:
   - List prioritized findings with severity (`P1`/`P2`/`P3`), path, line, cause, impact, and remediation.
   - Only when no `P1`/`P2` or material doc-drift findings remain, emit the PR stamp:
     `- [x] \`$project-review\` clean @ <40-hex-head-sha>`
