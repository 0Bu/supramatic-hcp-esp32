#!/usr/bin/env bash
# Actual UART integration unit against fake SDK/clock/UART, not physical proof.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$root/scripts/host-test-lib.sh"

all_suites=(
    homekit-runtime hcp-startup ulp-poc ulp-migration provisioning-network
    home-ui installer board-button home-management ota diagnostics mcp
    syslog matter-handoff hap-controllers native-mdns matter-light
)

if [ "$#" -gt 0 ]; then
    selected=()
    while [ "$#" -gt 0 ]; do
        case "$1" in
            --list)
                printf '%s\n' "${all_suites[@]}"
                exit 0
                ;;
            --suite)
                [ "$#" -ge 2 ] || { echo 'run-runtime-integration-tests: --suite requires a name' >&2; exit 2; }
                selected+=("$2")
                shift 2
                ;;
            -h|--help)
                echo 'usage: run-runtime-integration-tests.sh [--list] [--suite <name>...]' >&2
                exit 0
                ;;
            *)
                echo "run-runtime-integration-tests: unknown option: $1" >&2
                exit 2
                ;;
        esac
    done
    [ "${#selected[@]}" -gt 0 ] || { echo 'run-runtime-integration-tests: no suite selected' >&2; exit 2; }
    unique=()
    needs_vendor=0
    for suite in "${selected[@]}"; do
        matched=0
        for known in "${all_suites[@]}"; do
            if [ "$suite" = "$known" ]; then matched=1; break; fi
        done
        if [ "$matched" -eq 0 ]; then
            echo "run-runtime-integration-tests: unknown suite: $suite (use --list)" >&2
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
        echo 'run-runtime-integration-tests: vendor tree missing; run python3 scripts/fetch-components.py first' >&2
        exit 2
    fi
    for suite in "${unique[@]}"; do
        host_test_run "$root/scripts/test-${suite}.sh"
    done
    exit 0
fi

# Fail loudly instead of skipping the storage fixtures that need the pinned SDK tree.
if [ ! -f "$root/.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_core/CMakeLists.txt" ]; then
    echo 'run-runtime-integration-tests: vendor tree missing; run python3 scripts/fetch-components.py first' >&2
    exit 2
fi
build_dir="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-runtime.XXXXXX")"
trap 'rm -rf "$build_dir"' EXIT
host_test_build "$build_dir" OFF monitoring_runtime monitoring_matter_runtime hcp_runtime wifi_policy network_health status_led_runtime
ctest --test-dir "$build_dir" --output-on-failure -R '^(monitoring_runtime|monitoring_matter_runtime|monitoring_storage_failure|monitoring_unqualified|monitoring_heap|monitoring_budget|monitoring_protocol_progress|hcp_runtime|wifi_policy|network_health|status_led_runtime)$'
host_test_run "$root/scripts/test-homekit-runtime.sh"
host_test_run "$root/scripts/test-hcp-startup.sh"
host_test_run "$root/scripts/test-ulp-poc.sh"
host_test_run "$root/scripts/test-ulp-migration.sh"
host_test_run "$root/scripts/test-provisioning-network.sh"
host_test_run "$root/scripts/test-home-ui.sh"
host_test_run "$root/scripts/test-installer.sh"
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
