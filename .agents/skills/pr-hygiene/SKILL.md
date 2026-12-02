---
name: pr-hygiene
description: >-
  Screen repository diffs, commit messages, and PR prose for English-only language
  and accidental disclosure of private IPs, MACs, setup codes, keys, or NVS dumps.
---

# PR Hygiene

Read-only check covering both automated patterns and human prose in diffs, commit messages, and PR bodies.

## Checks

1. Run the automated publication privacy and merge-conflict hygiene scanners:
   - `python3 scripts/check-publication.py --index --show-paths`
   - `python3 scripts/check-publication.py --history HEAD --exclude origin/main --show-paths` (when unpushed commits exist)
   - `python3 tools/agent-hooks/pr_gate_lib.py --check-hygiene` (merge-conflict scan across diffs and untracked text files)
2. Inspect commit messages (`git log main..HEAD`) and planned PR title/body:
   - All project documentation, comments, commit messages, and PR descriptions must be in English.
   - Reject real LAN IPv4 addresses outside RFC 5737 documentation ranges (`192.0.2.0/24`, `198.51.100.0/24`, `203.0.113.0/24`) and loopback (`127.0.0.1`).
   - Reject real hardware MACs/BSSIDs, HomeKit setup codes/QR payloads, Matter onboarding codes/discriminators, Wi-Fi credentials, private PEM/key material, or raw NVS/coredump content.
   - Reject leftover merge conflict markers or temporary debug URLs/tokens.
3. Report any finding with file/line and redaction fix before pushing or opening/updating a PR.
