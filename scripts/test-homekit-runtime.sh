#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build_dir="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-homekit.XXXXXX")"
trap 'rm -rf "$build_dir"' EXIT
python3 "$root/scripts/extract-hap-bulk-read.py" \
    "$root/.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_core/src/esp_hap_serv.c" \
    "$build_dir/hap_bulk_read.inc"
compiler="${CXX:-c++}"
flags=(-std=c++17 -Wall -Wextra -Werror -I"$root/test/hap_fakes" -I"$root/test/fakes" -I"$root/main" -I"$build_dir")
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
"$compiler" "${flags[@]}" "$root/test/test_homekit_runtime.cpp" "$root/main/homekit_adapter.cpp" -o "$build_dir/homekit"
"$build_dir/homekit"
"$compiler" "${flags[@]}" -DCONFIG_SUPRAMATIC_MATTER_SETUP=1 \
    "$root/test/test_homekit_runtime.cpp" "$root/main/homekit_adapter.cpp" -o "$build_dir/homekit-matter"
"$build_dir/homekit-matter"
"$compiler" "${flags[@]}" -DCONFIG_SUPRAMATIC_HCP_RESPONDER=1 -DSUPRAMATIC_PROFILE_BUS_ONLY=1 \
    "$root/test/test_startup.cpp" "$root/main/app_main.cpp" -o "$build_dir/boot_bus"
"$build_dir/boot_bus"
"$compiler" "${flags[@]}" -DCONFIG_SUPRAMATIC_HCP_RESPONDER=1 -DCONFIG_SUPRAMATIC_HOMEKIT=1 -DSUPRAMATIC_PROFILE_HOMEKIT=1 \
    "$root/test/test_startup.cpp" "$root/main/app_main.cpp" -o "$build_dir/boot_hap"
"$build_dir/boot_hap"
"$compiler" "${flags[@]}" -DCONFIG_SUPRAMATIC_HCP_RESPONDER=1 -DCONFIG_SUPRAMATIC_HOMEKIT=1 -DCONFIG_SUPRAMATIC_MATTER_SETUP=1 -DSUPRAMATIC_PROFILE_HOMEKIT=1 -DSUPRAMATIC_PROFILE_HOMEKIT_MATTER=1 \
    "$root/test/test_startup.cpp" "$root/main/app_main.cpp" -o "$build_dir/boot_matter"
"$build_dir/boot_matter"
# The mismatched mode must fail to compile, not quietly select a default.
if "$compiler" "${flags[@]}" -DCONFIG_SUPRAMATIC_HCP_RESPONDER=1 -DSUPRAMATIC_PROFILE_HOMEKIT=1 \
    -c "$root/main/app_main.cpp" -o "$build_dir/bad.o" >"$build_dir/bad.log" 2>&1; then
    echo 'Mismatched build profile was accepted' >&2; exit 1
fi
grep -q 'Profile/config mismatch' "$build_dir/bad.log"
if "$compiler" "${flags[@]}" -DCONFIG_SUPRAMATIC_HCP_RESPONDER=1 -DCONFIG_SUPRAMATIC_HOMEKIT=1 -DCONFIG_SUPRAMATIC_MATTER_SETUP=1 -DSUPRAMATIC_PROFILE_HOMEKIT=1 \
    -c "$root/main/app_main.cpp" -o "$build_dir/bad_matter.o" >"$build_dir/bad_matter.log" 2>&1; then
    echo 'Mismatched matter build profile was accepted' >&2; exit 1
fi
grep -q 'Profile/config mismatch' "$build_dir/bad_matter.log"
"$root/scripts/test-hap-storage.sh"
