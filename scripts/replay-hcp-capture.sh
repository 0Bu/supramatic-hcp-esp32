#!/usr/bin/env bash
# Compare observed neutral replies with the product domain core, entirely offline.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
[ "$#" -eq 1 ] && [ -f "$1" ] || { echo 'usage: replay-hcp-capture.sh fixture.txt' >&2; exit 2; }
source "$root/scripts/host-test-lib.sh"
build_dir="$(mktemp -d "${TMPDIR:-/tmp}/supramatic-replay.XXXXXX")"
trap 'rm -rf "$build_dir"' EXIT
host_test_build "$build_dir" "${SUPRAMATIC_SANITIZERS:-OFF}" hcp_capture_replay
"$build_dir/hcp_capture_replay" "$1"
