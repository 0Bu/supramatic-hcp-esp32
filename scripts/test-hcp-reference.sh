#!/usr/bin/env bash
# Offline byte-golden and boundary tests for the isolated neutral reference.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$root/scripts/host-test-lib.sh"
build_dir="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-reference.XXXXXX")"
trap 'rm -rf "$build_dir"' EXIT
host_test_build "$build_dir" "${SUPRAMATIC_SANITIZERS:-OFF}" hcp_reference
ctest --test-dir "$build_dir" --output-on-failure -R '^hcp_reference$'
