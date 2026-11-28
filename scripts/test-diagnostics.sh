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
for scenario in valid none invalid_length partition_missing header_error corrupt read_error \
    image_error oversize summary_error fractional heartbeat_race send_error retained foreign \
    legacy_prefix legacy_foreign_prefix bad_digest unterminated_digest zero_digest running_digest_unset; do
    "$work/diagnostics" "$scenario" "$work/$scenario.json"
done
python3 - "$work" <<'PY'
import json, sys
from pathlib import Path
root=Path(sys.argv[1])
full_hash = bytes(range(32)).hex()
expected_status = dict(none='none', invalid_length='corrupt', partition_missing='read_error',
                       header_error='read_error', corrupt='corrupt', read_error='read_error',
                       image_error='read_error', oversize='read_error', summary_error='summary_unavailable')
expected_build = dict(valid=('matching', full_hash), fractional=('matching', full_hash),
                      heartbeat_race=('matching', full_hash), retained=('matching', full_hash),
                      foreign=('foreign', full_hash[:-1]+'e'),
                      legacy_prefix=('unknown', full_hash[:9]),
                      legacy_foreign_prefix=('unknown', 'f'+full_hash[1:9]),
                      running_digest_unset=('unknown', full_hash), bad_digest=('unknown', ''),
                      unterminated_digest=('unknown', ''), zero_digest=('unknown', ''))
for name in [*expected_status, *expected_build]:
    envelope = json.loads((root/f'{name}.json').read_text())
    assert envelope['jsonrpc'] == '2.0' and envelope['id'] == 42
    assert envelope['result']['isError'] is False
    data = json.loads(envelope['result']['content'][0]['text'])
    assert 'history' not in ((data.get('monitoring') or {}).get('heap') or {})
    crash = data['crash']
    assert crash['status']==expected_status.get(name, 'valid'), (name,data)
    assert (crash['build_match'], crash['elf_sha256']) == expected_build.get(name, ('unknown', ''))
    assert data['elf_sha256']==('0'*64 if name=='running_digest_unset' else full_hash)
    assert data['reset_reason']==('power_on' if name=='retained' else 'panic')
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
        assert len(data['crash']['backtrace'])==2
print('Diagnostics JSON: decoded responses, crash attribution, absent ages and owner heartbeat passed')
PY
