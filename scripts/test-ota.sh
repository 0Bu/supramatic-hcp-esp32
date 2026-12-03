#!/usr/bin/env bash
# Production OTA policy and adapter tests, not SDK cryptography or physical flash proof.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-ota.XXXXXX")"
trap 'rm -rf "$work"' EXIT
flags=(-std=c++17 -Wall -Wextra -Werror)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
"${CXX:-c++}" "${flags[@]}" -I"$root/main" "$root/test/test_ota_policy.cpp" -o "$work/policy"
"$work/policy"

"${CXX:-c++}" "${flags[@]}" -DCONFIG_SUPRAMATIC_MATTER_SETUP=1 -I"$root/main" "$root/test/test_ota_policy.cpp" -o "$work/policy-matter"
"$work/policy-matter"

"${CXX:-c++}" "${flags[@]}" -I"$root/main" -I"$root/test/fakes" "$root/test/test_ota_runtime.cpp" -o "$work/runtime"
"$work/runtime"

"${CXX:-c++}" "${flags[@]}" -DSUPRAMATIC_HCP_ULP=1 -DSUPRAMATIC_STABLE_OTA=1 -I"$root/test/ulp_fakes" \
    -I"$root/main" -I"$root/test/fakes" "$root/test/test_ota_runtime.cpp" -o "$work/ulp-runtime"
"$work/ulp-runtime"

"${CXX:-c++}" "${flags[@]}" -DSUPRAMATIC_PROFILE_HOMEKIT_MATTER=1 -DSUPRAMATIC_HCP_ULP=1 \
    -DSUPRAMATIC_STABLE_OTA=1 -I"$root/test/ulp_fakes" -I"$root/main" -I"$root/test/fakes" \
    "$root/test/test_ota_runtime.cpp" -o "$work/ulp-runtime-matter"
"$work/ulp-runtime-matter"

"${CXX:-c++}" "${flags[@]}" -DSUPRAMATIC_HCP_ULP=1 -DSUPRAMATIC_STABLE_OTA=1 -I"$root/test/ulp_fakes" \
    -I"$root/main" -I"$root/test/fakes" "$root/main/ota_release.cpp" \
    "$root/test/test_stable_release_runtime.cpp" -o "$work/release-runtime"
"$work/release-runtime"

"${CXX:-c++}" "${flags[@]}" -DSUPRAMATIC_PROFILE_HOMEKIT_MATTER=1 -DSUPRAMATIC_HCP_ULP=1 \
    -DSUPRAMATIC_STABLE_OTA=1 -I"$root/test/ulp_fakes" -I"$root/main" -I"$root/test/fakes" \
    "$root/main/ota_release.cpp" "$root/test/test_stable_release_runtime.cpp" \
    -o "$work/release-runtime-matter"
"$work/release-runtime-matter"

# Real product flash backend against strict address/failure adapters.
"${CXX:-c++}" "${flags[@]}" -I"$root/test/ulp_fakes" -I"$root/main" -I"$root/test/fakes" \
    "$root/test/test_ulp_flash_runtime.cpp" -o "$work/flash-runtime"
"$work/flash-runtime"
