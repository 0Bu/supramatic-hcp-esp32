#!/usr/bin/env bash
# Same clang-format18 contract as the MIT platform donor; first-party C++ only.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
formatter="${CLANG_FORMAT:-clang-format}"
"$formatter" --version | grep -Eq 'version 18\.' || {
    echo 'format: clang-format18 is required' >&2; exit 1;
}
python3 - "$root" "$formatter" <<'PY'
from pathlib import Path
import subprocess
import sys
root = Path(sys.argv[1])
files = sorted(str(path) for directory in ('main', 'test', 'spikes/ulp-hcp/main',
                                          'spikes/hcp-startup-capture/main',
                                          'spikes/hcp-reference-capture/main')
               for path in (root / directory).rglob('*')
               if path.suffix in {'.cpp', '.hpp', '.h', '.c'})
subprocess.run([sys.argv[2], '--dry-run', '--Werror', *files], check=True)
print(f'clang-format18: {len(files)} first-party files checked')
PY
