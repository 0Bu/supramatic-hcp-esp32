#!/usr/bin/env bash
# Same clang-format18 contract as the MIT platform donor; first-party C++ only.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
mode=check
if [ "$#" -gt 1 ]; then
    echo 'usage: run-format-check.sh [--fix]' >&2
    exit 2
fi
case "${1:-}" in
    '') ;;
    --fix) mode=fix ;;
    *) echo 'usage: run-format-check.sh [--fix]' >&2; exit 2 ;;
esac

formatter="${CLANG_FORMAT:-}"
if [ -z "$formatter" ]; then
    for candidate in \
        clang-format-18 \
        clang-format \
        /opt/homebrew/opt/llvm@18/bin/clang-format \
        /usr/local/opt/llvm@18/bin/clang-format; do
        if command -v "$candidate" >/dev/null 2>&1 && "$candidate" --version | grep -Eq 'version 18\.'; then
            formatter="$candidate"
            break
        fi
    done
fi
if [ -z "$formatter" ] || ! command -v "$formatter" >/dev/null 2>&1 || ! "$formatter" --version | grep -Eq 'version 18\.'; then
    echo 'format: clang-format18 is required' >&2
    exit 1
fi

python3 - "$root" "$formatter" "$mode" <<'PY'
from pathlib import Path
import subprocess
import sys

root = Path(sys.argv[1])
formatter = sys.argv[2]
mode = sys.argv[3]
files = sorted(
    str(path)
    for directory in (
        "main",
        "test",
        "spikes/ulp-hcp/main",
        "spikes/hcp-startup-capture/main",
        "spikes/hcp-reference-capture/main",
    )
    for path in (root / directory).rglob("*")
    if path.suffix in {".cpp", ".hpp", ".h", ".c"}
)
args = [formatter, "-i", *files] if mode == "fix" else [formatter, "--dry-run", "--Werror", *files]
subprocess.run(args, check=True)
verb = "formatted" if mode == "fix" else "checked"
print(f"clang-format18: {len(files)} first-party files {verb}")
PY
