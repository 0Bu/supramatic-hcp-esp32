#!/usr/bin/env bash
# Compile the actual STA restart methods against deterministic radio/event fakes.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-network.XXXXXX")"
trap 'rm -rf "$work"' EXIT
python3 - "$root" "$work" <<'PY'
from pathlib import Path
import re,sys
root,work=map(Path,sys.argv[1:])
source=(root/'main/provisioning.cpp').read_text()
def method(name,source=source):
    match=re.search(r'(?m)^.*\b'+name+r'\([^;]*?\) \{',source)
    assert match,name
    brace=source.index('{',match.start());depth=1;end=brace+1
    while depth:
        if source[end]=='{':depth+=1
        elif source[end]=='}':depth-=1
        end+=1
    return source[match.start():end]+'\n'
(work/'network_methods.inc').write_text(''.join(method(name) for name in
    ('desired','connect_current','scheduled_connect','reconnect','advance_station_restart')))
(work/'setup_http.inc').write_text(method('ensure_http_server'))
(work/'matter_management.inc').write_text(method('poll_matter_management'))
def declaration(name):
    start=source.index('struct '+name+' {');end=source.index('\n};',start)+3
    return source[start:end]+'\n'
(work/'mdns_methods.inc').write_text(declaration('NetworkName')+'NetworkName network_name;\n'+method('refresh_mdns')+declaration('View')+method('setup_network_ready')+method('announce_lan')+method('announce_setup')+method('lan_ui'))

PY
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then
    flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$root/test/fakes" -I"$work" \
    "$root/test/test_provisioning_network.cpp" -o "$work/network"
"$work/network"
for enabled in 0 1; do
    "${CXX:-c++}" "${flags[@]}" -DCONFIG_SUPRAMATIC_MATTER_SETUP="$enabled" \
        -I"$root/main" -I"$root/test/fakes" -I"$work" \
        "$root/test/test_mdns_runtime.cpp" -o "$work/mdns-$enabled"
    "$work/mdns-$enabled"
done
"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$work" \
    "$root/test/test_setup_http.cpp" -o "$work/setup-http"
"$work/setup-http"
"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$work" \
    "$root/test/test_provisioning_matter_recovery.cpp" -o "$work/matter-management"
"$work/matter-management"
