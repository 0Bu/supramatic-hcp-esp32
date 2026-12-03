#!/usr/bin/env bash
# The actual button gesture, factory reset, LED warnings and the AtomS3 Lite mapping; no physical button proof.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-button.XXXXXX")"
trap 'rm -rf "$work"' EXIT
python3 - "$root" "$work" <<'PY'
from pathlib import Path
import sys
root,work=map(Path,sys.argv[1:])
source=(root/'main/provisioning.cpp').read_text()
methods=[]
for signature in ('bool erase_setup_storage() {','void factory_reset() {','void handle_button(ButtonEvent event, bool) {','void poll_button(uint64_t now) {'):
    start=source.index(signature)
    brace=source.index('{',start);depth=1;end=brace+1
    while depth:
        if source[end]=='{':depth+=1
        elif source[end]=='}':depth-=1
        end+=1
    methods.append(source[start:end])
(work/'button_method.inc').write_text('\n'.join(methods)+'\n')
PY
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then
    flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"${CXX:-c++}" "${flags[@]}" -DSUPRAMATIC_BOARD_ATOMS3_LITE_A131=1 \
    -I"$root/main" -I"$root/test/fakes" -I"$work" "$root/test/test_board_button.cpp" -o "$work/button"
"$work/button"
"${CXX:-c++}" "${flags[@]}" -DSUPRAMATIC_BOARD_ATOMS3_LITE_A131=1 -DCONFIG_SUPRAMATIC_MATTER_SETUP=1 \
    -I"$root/main" -I"$root/test/fakes" -I"$work" "$root/test/test_board_button.cpp" -o "$work/button-matter"
"$work/button-matter"
# Old build defines must fail, never silently select Atom pins for a formerly different board.
if "${CXX:-c++}" "${flags[@]}" -DSUPRAMATIC_BOARD_XIAO_BENCH=1 \
    -I"$root/main" -I"$root/test/fakes" -I"$work" -c "$root/test/test_board_button.cpp" \
    -o "$work/unsupported.o" >"$work/unsupported.log" 2>&1; then
    echo 'Unsupported legacy board selection was accepted' >&2; exit 1
fi
rg -q 'Unsupported legacy board selection' "$work/unsupported.log" 2>/dev/null || grep -q 'Unsupported legacy board selection' "$work/unsupported.log"
