#!/usr/bin/env bash
# Production forwarding, checked NVS and a real UDP loopback receiver; never contacts a device.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-syslog.XXXXXX")"
trap 'rm -rf "$work"' EXIT
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then
    flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer)
fi
for kind in runtime store udp; do
    unit=syslog.cpp
    if [ "$kind" != runtime ]; then unit="syslog_$kind.cpp"; fi
    "${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$root/test/fakes" \
        "$root/test/test_syslog_$kind.cpp" "$root/main/$unit" \
        -o "$work/$kind"
    "$work/$kind"
done
