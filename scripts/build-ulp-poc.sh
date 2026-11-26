#!/usr/bin/env bash
# Run through the pinned SDK wrapper. No signing, USB or live-device operations.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"
if [ "${IDF_PATH:-}" = "" ]; then
    exec "$root/scripts/idf-docker.sh" scripts/build-ulp-poc.sh "$@"
fi
[ "$#" -le 1 ] || { echo 'usage: scripts/build-ulp-poc.sh [a|b]' >&2; exit 2; }
case "${1:-a}" in
    a) generation=1; build_dir=build/ulp_bridge_a ;;
    b) generation=2; build_dir=build/ulp_bridge_b ;;
    *) echo 'Expected isolated diagnostic generation a or b' >&2; exit 2 ;;
esac
[ "$(idf.py --version)" = "ESP-IDF $(scripts/idf-version.sh)" ] || {
    echo 'ULP PoC requires the pinned SDK' >&2; exit 1;
}
export IDF_COMPONENT_MANAGER=0
mkdir -p "$build_dir"
rm -f "$build_dir/sdkconfig" "$build_dir/sdkconfig.old"
idf.py -C spikes/ulp-hcp -B "$root/$build_dir" -DPOC_GENERATION="$generation" \
    -DIDF_TARGET=esp32s3 -DSUPRAMATIC_BOARD=atoms3_lite_a131 \
    "-DSDKCONFIG=$root/$build_dir/sdkconfig" \
    "-DSDKCONFIG_DEFAULTS=$root/spikes/ulp-hcp/sdkconfig.defaults" reconfigure
cmake --build "$build_dir" --parallel 2
python3 scripts/check-ulp-poc.py "$build_dir"
