#!/usr/bin/env bash
# Host checks only. They cannot establish ULP timing, reset retention or drive acceptance.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-ulp-test.XXXXXX")"
trap 'rm -rf "$work"' EXIT
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
"${CXX:-c++}" "${flags[@]}" -I"$root/main" "$root/test/test_ulp_poc.cpp" -o "$work/ulp"
"$work/ulp"
"${CXX:-c++}" "${flags[@]}" "$root/test/test_ulp_owner.cpp" -o "$work/owner"
"$work/owner"
"${CXX:-c++}" "${flags[@]}" "$root/test/test_ulp_scratch.cpp" -o "$work/scratch"
"$work/scratch"
python3 "$root/test/test_ulp_runner.py"
python3 "$root/test/test_ulp_handoff.py"
