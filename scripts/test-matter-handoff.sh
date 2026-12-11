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
def extract(signatures):
    out = []
    for signature in signatures:
        start = source.rindex('\n', 0, source.index(signature)) + 1  # keep the aligned declaration line
        brace = source.index('{', start)
        depth, end = 1, brace + 1
        while depth:
            if source[end] == '{': depth += 1
            elif source[end] == '}': depth -= 1
            end += 1
        if signature.startswith('class '):
            end = source.index(';', end) + 1
        out.append(source[start:end])
    return '\n'.join(out) + '\n'

(work / 'handoff_methods.inc').write_text(extract((
    'record_fault(', 'persist(Mode mode)', 'void poll(bool storage_ok)',
    'const char* error_reason()', 'error_code()', 'bool get_pairing_codes(',
)))
(work / 'matter_callbacks.inc').write_text(extract((
    'void event_cb(', 'esp_err_t identify_cb(', 'bool http_start_ready()',
    'bool has_station_ip(', 'bool take_credentials(', 'void credentials_saved()',
)))
(work / 'fabric_methods.inc').write_text(extract((
    'bool try_lock_chip_stack()', 'bool remove_fabrics()', 'open_commissioning()', 'unpair()',
)))
(work / 'closure_reconcile.inc').write_text(extract((
    'chip::app::Clusters::ClosureControl::CurrentPositionEnum\nto_chip_position(',
    'chip::app::Clusters::ClosureControl::MainStateEnum\nto_chip_main_state(',
    'void invalidate_closure_caches()',
    'class ClosureDelegate final', 'class ClosureDimensionDelegate final',
    'void report_closure_dimension(', 'void report_closure(',
)))
(work / 'startup_recovery.inc').write_text(extract((
    'record_fault(', 'persist(Mode mode)', 'bool try_lock_chip_stack()', 'bool remove_fabrics()',
    'void complete_initial_fabric_sync(', 'bool start(bool wifi_configured)',
    'bool recovery_restart_required()', 'bool erase()',
)))
PY
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then
    flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$root/test/fakes" -I"$work" \
    "$root/test/test_matter_runtime.cpp" -o "$work/handoff"
"$work/handoff"
"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$work" -I"$root/test/network_fakes" -I"$root/test/fakes" "$root/test/test_matter_callbacks.cpp" \
    -o "$work/callbacks"
"$work/callbacks"
# The irreversible fabric removal runs against a CHIP fabric-table fixture.
"${CXX:-c++}" "${flags[@]}" -I"$work" "$root/test/test_matter_fabric.cpp" -o "$work/fabric"
"$work/fabric"
"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$work" \
    "$root/test/test_matter_closure_reconcile.cpp" -o "$work/closure_reconcile"
"$work/closure_reconcile"
"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$root/test/fakes" -I"$work" \
    "$root/test/test_matter_startup_recovery.cpp" -o "$work/startup_recovery"
"$work/startup_recovery"
