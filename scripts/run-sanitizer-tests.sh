#!/usr/bin/env bash
# Fail closed when the compiler/runtime cannot execute ASan + UBSan.
set -euo pipefail
ulimit -c 0
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$root/scripts/host-test-lib.sh"

all_suites=(
    homekit-runtime hcp-startup ulp-poc ulp-migration provisioning-network
    board-button home-management ota diagnostics mcp
    syslog matter-handoff hap-controllers native-mdns matter-light
)

selected=()
if [ "$#" -gt 0 ]; then
    while [ "$#" -gt 0 ]; do
        case "$1" in
            --list)
                printf '%s\n' "${all_suites[@]}"
                exit 0
                ;;
            --suite)
                [ "$#" -ge 2 ] || { echo 'run-sanitizer-tests: --suite requires a name' >&2; exit 2; }
                selected+=("$2")
                shift 2
                ;;
            -h|--help)
                echo 'usage: run-sanitizer-tests.sh [--list] [--suite <name>...]' >&2
                exit 0
                ;;
            *)
                echo "run-sanitizer-tests: unknown option: $1" >&2
                exit 2
                ;;
        esac
    done
    [ "${#selected[@]}" -gt 0 ] || { echo 'run-sanitizer-tests: no suite selected' >&2; exit 2; }
    unique=()
    needs_vendor=0
    for suite in "${selected[@]}"; do
        matched=0
        for known in "${all_suites[@]}"; do
            if [ "$suite" = "$known" ]; then matched=1; break; fi
        done
        if [ "$matched" -eq 0 ]; then
            echo "run-sanitizer-tests: unknown or non-sanitizer suite: $suite (use --list)" >&2
            exit 2
        fi
        seen=0
        for existing in "${unique[@]+"${unique[@]}"}"; do
            if [ "$suite" = "$existing" ]; then seen=1; break; fi
        done
        if [ "$seen" -eq 0 ]; then
            unique+=("$suite")
            case "$suite" in homekit-runtime|hap-controllers) needs_vendor=1 ;; esac
        fi
    done
    if [ "$needs_vendor" -eq 1 ] && [ ! -f "$root/.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_core/CMakeLists.txt" ]; then
        echo 'run-sanitizer-tests: vendor tree missing; run python3 scripts/fetch-components.py first' >&2
        exit 2
    fi
    if [ "$(uname -s)" = Linux ]; then
        export ASAN_OPTIONS=abort_on_error=1:detect_leaks=1:strict_string_checks=1
        export LSAN_OPTIONS=exitcode=23
    else
        export ASAN_OPTIONS=abort_on_error=1:detect_leaks=0:strict_string_checks=1
    fi
    export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
    export SUPRAMATIC_SANITIZERS=1
    for suite in "${unique[@]}"; do
        host_test_run "$root/scripts/test-${suite}.sh"
    done
    exit 0
fi

if [ ! -f "$root/.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_core/CMakeLists.txt" ]; then
    echo 'run-sanitizer-tests: vendor tree missing; run python3 scripts/fetch-components.py first' >&2
    exit 2
fi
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
export SUPRAMATIC_SANITIZERS=1
host_test_run "$root/scripts/test-homekit-runtime.sh"
host_test_run "$root/scripts/test-hcp-startup.sh"
host_test_run "$root/scripts/test-ulp-poc.sh"
host_test_run "$root/scripts/test-ulp-migration.sh"
host_test_run "$root/scripts/test-provisioning-network.sh"
host_test_run "$root/scripts/test-board-button.sh"
host_test_run "$root/scripts/test-home-management.sh"
host_test_run "$root/scripts/test-ota.sh"
host_test_run "$root/scripts/test-diagnostics.sh"
host_test_run "$root/scripts/test-mcp.sh"
host_test_run "$root/scripts/test-syslog.sh"
host_test_run "$root/scripts/test-matter-handoff.sh"
host_test_run "$root/scripts/test-hap-controllers.sh"
host_test_run "$root/scripts/test-native-mdns.sh"
host_test_run "$root/scripts/test-matter-light.sh"
