#!/usr/bin/env bash
# Execute the production handoff state machine against clock, persistence and CHIP adapters.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-handoff.XXXXXX")"
trap 'rm -rf "$work"' EXIT
python3 - "$root" "$work" <<'PY'
from pathlib import Path
import sys
root, work = map(Path, sys.argv[1:])
source = (root / 'main/matter_setup.cpp').read_text()
methods = []
for signature in ('record_fault(', 'persist(Mode mode)',
                  'void poll(bool storage_ok)',
                  'const char* error_reason()', 'error_code()',
                  'bool get_pairing_codes('):
    start = source.rindex('\n', 0, source.index(signature)) + 1  # keep the aligned declaration line
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        if source[end] == '{': depth += 1
        elif source[end] == '}': depth -= 1
        end += 1
    methods.append(source[start:end])
(work / 'handoff_methods.inc').write_text('\n'.join(methods) + '\n')
callbacks = []
for signature in ('void event_cb(', 'esp_err_t identify_cb(', 'bool http_start_ready()'):
    start = source.rindex('\n', 0, source.index(signature)) + 1
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        if source[end] == '{': depth += 1
        elif source[end] == '}': depth -= 1
        end += 1
    callbacks.append(source[start:end])
(work / 'matter_callbacks.inc').write_text('\n'.join(callbacks) + '\n')
fabric = []
for signature in ('bool try_lock_chip_stack()', 'bool remove_fabrics()', 'open_commissioning()', 'unpair()'):
    start = source.rindex('\n', 0, source.index(signature)) + 1
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        if source[end] == '{': depth += 1
        elif source[end] == '}': depth -= 1
        end += 1
    fabric.append(source[start:end])
(work / 'fabric_methods.inc').write_text('\n'.join(fabric) + '\n')
PY
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then
    flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$root/test/fakes" -I"$work" \
    "$root/test/test_matter_runtime.cpp" -o "$work/handoff"
"$work/handoff"
"${CXX:-c++}" "${flags[@]}" -I"$work" "$root/test/test_matter_callbacks.cpp" -o "$work/callbacks"
"$work/callbacks"
# The irreversible fabric removal runs against a CHIP fabric-table fixture.
"${CXX:-c++}" "${flags[@]}" -I"$work" "$root/test/test_matter_fabric.cpp" -o "$work/fabric"
"$work/fabric"
