#!/usr/bin/env bash
# Actual native SDK provider: failed init, commit, readback, delete and namespace isolation.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-hap-storage.XXXXXX")"
trap 'rm -rf "$work"' EXIT
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
"${CXX:-c++}" "${flags[@]}" -I"$root/test/hap_fakes" -I"$root/test/fakes" -I"$root/main" \
    -I"$root/.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_platform/include" \
    "$root/test/test_hap_storage.cpp" "$root/main/hap_platform.cpp" -o "$work/storage"
"$work/storage"
echo 'Native HAP storage: checked persistence, failures and isolated namespaces passed'
