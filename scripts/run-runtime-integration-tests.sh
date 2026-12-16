#!/usr/bin/env bash
# Actual UART integration unit against fake SDK/clock/UART, not physical proof.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# Fail loudly instead of skipping the storage fixtures that need the pinned SDK tree.
if [ ! -f "$root/.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_core/CMakeLists.txt" ]; then
    echo 'run-runtime-integration-tests: vendor tree missing; run python3 scripts/fetch-components.py first' >&2
    exit 2
fi
source "$root/scripts/host-test-lib.sh"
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
