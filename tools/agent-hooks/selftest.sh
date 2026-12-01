#!/usr/bin/env bash
# Offline verification of Antigravity safety hooks, PR gate rules, and hygiene scanner.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
export PYTHONDONTWRITEBYTECODE=1
python3 -m unittest discover -s "$root/tools/agent-hooks" -p 'test_*.py' -v
