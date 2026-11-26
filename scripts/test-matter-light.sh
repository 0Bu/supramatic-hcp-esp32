#!/usr/bin/env bash
# Exercise the production Matter light adapter against bounded SDK and HCP fixtures.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-light.XXXXXX")"
trap 'rm -rf "$work"' EXIT
python3 - "$root" "$work" <<'PY'
from pathlib import Path
import sys
root, work = map(Path, sys.argv[1:])
s = (root/'main/matter_setup.cpp').read_text()
a = s.index('// --- MATTER LIGHT ADAPTER BEGIN ---')
b = s.index('// --- MATTER LIGHT ADAPTER END ---', a)
(work/'light_adapter.inc').write_text(s[a:b])
PY
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$work" "$root/test/test_matter_light.cpp" -o "$work/light"
"$work/light"
