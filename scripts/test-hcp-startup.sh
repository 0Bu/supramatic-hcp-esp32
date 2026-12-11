#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build_dir="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-hcp-startup.XXXXXX")"
trap 'rm -rf "$build_dir"' EXIT
flags=(-std=c++17 -Wall -Wextra -Werror -pthread)
if [ "${SUPRAMATIC_SANITIZERS:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
"${CXX:-c++}" "${flags[@]}" -I"$root/test/fakes" -I"$root/main" \
    "$root/test/test_hcp_startup_runtime.cpp" "$root/main/hcp_bus_esp32.cpp" \
    "$root/main/hcp_bus.cpp" -o "$build_dir/startup"
for scenario in success stop_preserves_light delayed create_failure uart_failure snapshot_failure admission_failure; do "$build_dir/startup" "$scenario"; done

"${CXX:-c++}" "${flags[@]}" -DSUPRAMATIC_HCP_ULP=1 \
    -I"$root/test/fakes" -I"$root/main" \
    "$root/test/test_hcp_startup_runtime.cpp" "$root/main/hcp_bus_esp32.cpp" -o "$build_dir/ulp"
"$build_dir/ulp" stop_epoch
"$build_dir/ulp" position_gap

"${CXX:-c++}" "${flags[@]}" -DSUPRAMATIC_PROFILE_HOMEKIT=1 \
    -I"$root/test/fakes" -I"$root/main" \
    "$root/test/test_hcp_startup_runtime.cpp" "$root/main/hcp_bus_esp32.cpp" \
    "$root/main/hcp_bus.cpp" -o "$build_dir/ota"
"$build_dir/ota" ota

"${CXX:-c++}" "${flags[@]}" -DSUPRAMATIC_PROFILE_HOMEKIT=1 \
    -I"$root/test/fakes" -I"$root/main" \
    "$root/test/test_hcp_update_barrier.cpp" "$root/main/hcp_bus_esp32.cpp" \
    "$root/main/hcp_bus.cpp" -o "$build_dir/barrier"
"$build_dir/barrier"
