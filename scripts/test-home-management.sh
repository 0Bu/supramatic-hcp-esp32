#!/usr/bin/env bash
# Actual production owner authorization and setup-code HTTP response against bounded fakes.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-home-management.XXXXXX")"
trap 'rm -rf "$work"' EXIT
python3 - "$root" "$work" <<'PY'
from pathlib import Path
import sys
root,work=map(Path,sys.argv[1:])
s=(root/'main/provisioning.cpp').read_text()
def block(start):
    begin=s.index(start);brace=s.index('{',begin);end=brace+1;depth=1
    while depth:
        if s[end]=='{':depth+=1
        elif s[end]=='}':depth-=1
        end+=1
    return s[begin:end]+(';' if start.startswith(('struct ', 'enum ')) else '')+'\n'
(work/'home_management_types.inc').write_text(''.join(block(x) for x in (
    'struct Request {','struct Result {','struct View {')))
(work/'home_management_methods.inc').write_text(''.join(block(x) for x in (
    'void set_door_feedback(View& view, const GarageObservation& observation, uint64_t now_us) {',
    'esp_err_t verify_syslog_save_target(',
    'Result execute(const Request& request) {','esp_err_t send_pairing(httpd_req_t* req, const View& view) {',
    'esp_err_t send_status(httpd_req_t* req, const View& view) {')))
PY
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then
    flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$root/test/fakes" -I"$work" \
    "$root/test/test_home_management_runtime.cpp" -o "$work/home-management"
"$work/home-management" | tee "$work/results"
python3 - "$work/results" <<'PY'
from pathlib import Path
import json,sys
records=[json.loads(line.removeprefix('STATUS_JSON ')) for line in Path(sys.argv[1]).read_text().splitlines() if line.startswith('STATUS_JSON ')]
assert len(records)==2
assert records[0]['homekit_authenticated'] is True
assert records[0]['homekit_serial'] == 'AABBCCDDEEFF'
assert records[0]['matter_fabrics'] == 4294967295
assert records[1]['homekit_authenticated'] is False
assert records[1]['homekit_serial'] == ''
assert records[1]['matter_fabrics'] == 0
assert records[0]['network']['rssi']==-48
assert records[0]['network']['ssid']=='Garage "<Lab>"\\ é'
assert records[0]['network']['standard']=='Wi-Fi 4'
assert records[0]['door_name']=='Garage "Nord"\\ é'
assert records[1]['door_name']==''
assert records[0]['network']['recovery_requests']==4294967295
assert records[0]['network']['probe_uptime_ms']==18446744073709551615
assert records[1]['network']['rssi'] is None
assert records[1]['network']['ssid'] is None
assert records[1]['network']['standard']==''
assert all(all(secret not in json.dumps(row) for secret in ('saved-network','135-79-246','password','bssid')) for row in records)
print('Status JSON: escaped LAN SSID, Wi-Fi standard, full counters and omission of credentials passed')
PY
