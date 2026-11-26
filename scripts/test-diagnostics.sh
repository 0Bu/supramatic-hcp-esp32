#!/usr/bin/env bash
# Actual diagnostics adapter with fake HTTP/flash; no device or intentional panic.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-diagnostics.XXXXXX")"
trap 'rm -rf "$work"' EXIT
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then
    flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"${CXX:-c++}" "${flags[@]}" -I"$root/test/fakes" -I"$root/main" \
    "$root/test/test_diagnostics_runtime.cpp" "$root/main/diagnostics.cpp" -o "$work/diagnostics"
for scenario in valid none invalid_length partition_missing header_error corrupt read_error image_error oversize summary_error fractional heartbeat_race send_error; do
    "$work/diagnostics" "$scenario" "$work/$scenario.json"
done
python3 - "$work" <<'PY'
import json, sys
from pathlib import Path
root=Path(sys.argv[1])
for name, status in dict(valid='valid', none='none', invalid_length='corrupt', partition_missing='read_error', header_error='read_error', corrupt='corrupt', read_error='read_error',
                         image_error='read_error', oversize='read_error', summary_error='summary_unavailable', fractional='valid', heartbeat_race='valid').items():
    data=json.loads((root/f'{name}.json').read_text())
    assert data['crash']['status']==status, (name,data)
    assert data['elf_sha256']==bytes(range(32)).hex()
    assert data['owner_age_ms']==700
    assert data['heap']['minimum_internal']==80000
    assert data['stack_free_bytes']==dict(hcp=0,owner=1234,http=1234)
    if name=='fractional':
        assert data['hcp']['contact_age_ms']==0 and data['hcp']['worker_age_ms']==0
        assert data['hcp']['connected'] is True
    else:
        assert data['hcp']['contact_age_ms'] is None
        assert data['hcp']['worker_age_ms'] is None
    assert data['hcp']['door_state']=='unknown'
    if name=='valid':
        assert data['crash']['task']=='T'*16
        assert data['crash']['elf_sha256']=='a'*64
        assert len(data['crash']['backtrace'])==2
print('Diagnostics JSON: decoded complete responses, crash errors, absent ages and owner heartbeat passed')
PY
