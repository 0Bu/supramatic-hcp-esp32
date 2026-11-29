#!/usr/bin/env bash
# Production IDF-free headers on the host; no bus, network, Docker or hardware.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$root/scripts/host-test-lib.sh"
build_dir="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-logic.XXXXXX")"
trap 'rm -rf "$build_dir"' EXIT
host_test_build "$build_dir" OFF supervision logic_tests garage_commands door_target hcp_pause hcp_reference hcp_capture_replay ulp_poc ulp_resident hcp_ulp_mailbox hcp_ulp_policy wifi_policy fuzz_hcp homekit_logic matter_closure_logic provisioning_logic lan_session setup_store diagnostics_logic matter_handoff
ctest --test-dir "$build_dir" --output-on-failure -R '^(supervision|logic_tests|garage_commands|door_target|hcp_pause|hcp_reference|hcp_recorded_scan|hcp_recorded_scan_canary|ulp_poc|ulp_resident|hcp_ulp_mailbox|hcp_ulp_policy|wifi_policy|fuzz_hcp|homekit_logic|matter_closure_logic|provisioning_logic|lan_session|setup_store|diagnostics_logic|matter_handoff)$'
