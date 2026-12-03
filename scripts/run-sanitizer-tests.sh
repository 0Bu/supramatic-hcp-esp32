#!/usr/bin/env bash
# Fail closed when the compiler/runtime cannot execute ASan + UBSan.
set -euo pipefail
ulimit -c 0
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [ ! -f "$root/.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_core/CMakeLists.txt" ]; then
    echo 'run-sanitizer-tests: vendor tree missing; run python3 scripts/fetch-components.py first' >&2
    exit 2
fi
source "$root/scripts/host-test-lib.sh"
build_dir="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-sanitizers.XXXXXX")"
trap 'rm -rf "$build_dir"' EXIT
if [ "$(uname -s)" = Linux ]; then
    export ASAN_OPTIONS=abort_on_error=1:detect_leaks=1:strict_string_checks=1
    export LSAN_OPTIONS=exitcode=23
else
    export ASAN_OPTIONS=abort_on_error=1:detect_leaks=0:strict_string_checks=1
fi
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
host_test_build "$build_dir" ON sanitizer_probe
ctest --test-dir "$build_dir" --output-on-failure -R '^sanitizer_probe$' || {
    echo 'sanitizer gate: ASan/UBSan runtime unavailable; no sanitizer proof and no fallback' >&2
    exit 1
}
python3 "$root/scripts/check-sanitizer-tripwires.py" "$build_dir/sanitizer_probe"
# Build every host target the ctest step below selects. An explicit list silently turned into
# "Not Run" when a new fixture was added, so the target set now follows test/CMakeLists.txt.
cmake --build "$build_dir" --parallel 2 --target all
ctest --test-dir "$build_dir" --output-on-failure -E '^sanitizer_probe$'
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-homekit-runtime.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-hcp-startup.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-ulp-poc.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-ulp-migration.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-provisioning-network.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-board-button.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-home-management.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-ota.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-diagnostics.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-mcp.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-syslog.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-matter-handoff.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-hap-controllers.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-native-mdns.sh"
SUPRAMATIC_SANITIZERS=1 "$root/scripts/test-matter-light.sh"
