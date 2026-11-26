#!/usr/bin/env bash
# Compile actual native mDNS ownership in standalone and Matter-enabled builds.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-native-mdns.XXXXXX")"
trap 'rm -rf "$work"' EXIT
python3 - "$root" "$work" <<'PY'
from pathlib import Path
import re
import sys
root,work=map(Path,sys.argv[1:])
source=(root/'main/native_wifi.cpp').read_text()
start=re.search(r'bool\s+initialize_mdns\(\)',source).start();brace=source.index('{',start);end=brace+1;depth=1
while depth:
    if source[end]=='{':depth+=1
    elif source[end]=='}':depth-=1
    end+=1
(work/'native_mdns.inc').write_text(source[start:end]+'\n')
PY
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
for enabled in 0 1; do
    "${CXX:-c++}" "${flags[@]}" -DCONFIG_SUPRAMATIC_MATTER_SETUP="$enabled" \
        -I"$work" "$root/test/test_native_mdns.cpp" -o "$work/mdns-$enabled"
    "$work/mdns-$enabled"
done
