#!/usr/bin/env bash
# Hardware-free source, partition, pinning and workflow trust-boundary contracts.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export PYTHONDONTWRITEBYTECODE=1
python3 -m unittest discover -s "$root/test/contracts" -p 'test_*.py' -v
python3 "$root/scripts/fetch-components.py" --verify-pins
"$root/scripts/verify-vendored-esptool-js.sh"
