#!/usr/bin/env bash
# Actual management endpoint against failure adapters; no hardware or cryptographic proof.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-migration.XXXXXX")"
trap 'rm -rf "$work"' EXIT
flags=(-std=c++17 -Wall -Wextra -Werror -ffunction-sections -fdata-sections)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
case "$(uname -s)" in Darwin) flags+=(-Wl,-dead_strip) ;; *) flags+=(-Wl,--gc-sections) ;; esac
"${CXX:-c++}" "${flags[@]}" -DSUPRAMATIC_HCP_ULP=1 -DSUPRAMATIC_ULP_RESIDENT_BRIDGE=1 \
    -I"$root/test/migration_fakes" -I"$root/test/ulp_fakes" -I"$root/test/fakes" -I"$root/main" \
    "$root/test/test_ulp_migration_runtime.cpp" -o "$work/runtime"
"$work/runtime"
