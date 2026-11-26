#!/usr/bin/env bash
# Build a neutral native-UART reference; no signing, USB or device writes.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"
if [ "${IDF_PATH:-}" = "" ]; then
    exec "$root/scripts/idf-docker.sh" scripts/build-hcp-reference-capture.sh "$@"
fi
[ "$#" -eq 1 ] || { echo 'usage: scripts/build-hcp-reference-capture.sh CONFIRMED_MAC' >&2; exit 2; }
[ "$(idf.py --version)" = "ESP-IDF $(scripts/idf-version.sh)" ] || exit 1
export IDF_COMPONENT_MANAGER=0
build_dir="$root/build/hcp_reference_capture"
mkdir -p "$build_dir"
rm -f "$build_dir/sdkconfig" "$build_dir/sdkconfig.old"
idf.py -C spikes/hcp-reference-capture -B "$build_dir" \
    -DIDF_TARGET=esp32s3 -DSUPRAMATIC_BOARD=atoms3_lite_a131 \
    "-DSUPRAMATIC_CAPTURE_MAC=$1" \
    "-DSDKCONFIG=$build_dir/sdkconfig" \
    "-DSDKCONFIG_DEFAULTS=$root/spikes/hcp-reference-capture/sdkconfig.defaults" reconfigure
cmake --build "$build_dir" --parallel 2
python3 scripts/check-hcp-reference-capture.py "$build_dir"
