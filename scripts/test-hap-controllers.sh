#!/usr/bin/env bash
# Run actual adapted SDK controller and pairing methods, including failed persistence.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-hap-controllers.XXXXXX")"
trap 'rm -rf "$work"' EXIT
python3 - "$root" "$work" <<'PY'
from pathlib import Path
import sys
root,work=map(Path,sys.argv[1:])
sdk=root/'.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_core/src'
units=[]
for name, signatures in {
    'esp_hap_controllers.c':['int hap_controller_save(', 'int hap_controller_remove(', 'int hap_get_paired_controller_count(', 'hap_ctrl_data_t *hap_controller_get_empty_loc(', 'hap_ctrl_data_t *hap_get_controller('],
    'esp_hap_pairings.c':['int hap_remove_all_controllers(', 'static int hap_process_pair_add('],
}.items():
    source=(sdk/name).read_text()
    units.append(source[:source.index('*/')+2])
    for signature in signatures:
        start=source.index(signature);brace=source.index('{',start);end=brace+1;depth=1
        while depth:
            if source[end]=='{':depth+=1
            elif source[end]=='}':depth-=1
            end+=1
        units.append(source[start:end])
source=(sdk/'esp_hap_pair_setup.c').read_text()
start=source.index('void hap_set_setup_code(');brace=source.index('{',start);end=brace+1;depth=1
while depth:
    if source[end]=='{':depth+=1
    elif source[end]=='}':depth-=1
    end+=1
units.append('static uint32_t project_code_generation;')
units.append(source[start:end])
start=source.index('int hap_pair_setup_process(')
end=source.index('\tuint8_t recv_state = hap_pair_setup_get_received_state',start)
units.append(source[start:end]+'return HAP_SUCCESS;\n}')
(work/'hap_controller_methods.inc').write_text('\n'.join(units)+'\n')
PY
flags=(-std=c++17 -Wall -Wextra -Werror -Wno-unused-parameter)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
"${CXX:-c++}" "${flags[@]}" -I"$root/.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_core/src/priv_includes" \
    -I"$work" "$root/test/test_hap_controllers.cpp" -o "$work/controllers"
"$work/controllers"
