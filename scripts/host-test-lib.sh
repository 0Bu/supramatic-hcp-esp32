#!/usr/bin/env bash
# Shared host build orchestration. Callers own cleanup and choose the actual tests.
set -euo pipefail
host_test_build() {
    local build_dir="$1" sanitizers="$2"
    shift 2
    cmake -S "$root/test" -B "$build_dir" \
        -DCMAKE_BUILD_TYPE=Debug -DSUPRAMATIC_SANITIZERS="$sanitizers"
    cmake --build "$build_dir" --parallel 2 --target "$@"
}
