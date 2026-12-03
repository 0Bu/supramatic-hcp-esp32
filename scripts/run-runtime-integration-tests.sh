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
"$root/scripts/test-homekit-runtime.sh"
"$root/scripts/test-hcp-startup.sh"
"$root/scripts/test-ulp-poc.sh"
"$root/scripts/test-ulp-migration.sh"
"$root/scripts/test-provisioning-network.sh"
"$root/scripts/test-home-ui.sh"
"$root/scripts/test-installer.sh"
"$root/scripts/test-board-button.sh"
"$root/scripts/test-home-management.sh"
"$root/scripts/test-ota.sh"
"$root/scripts/test-diagnostics.sh"
"$root/scripts/test-mcp.sh"
"$root/scripts/test-syslog.sh"
"$root/scripts/test-matter-handoff.sh"
"$root/scripts/test-hap-controllers.sh"
"$root/scripts/test-native-mdns.sh"
"$root/scripts/test-matter-light.sh"
