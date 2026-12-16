#!/usr/bin/env bash
# Shared host build and test-runner helpers. Callers own cleanup and choose the actual tests.
set -euo pipefail
host_test_build() {
    local build_dir="$1" sanitizers="$2"
    shift 2
    cmake -S "$root/test" -B "$build_dir" \
        -DCMAKE_BUILD_TYPE=Debug -DSUPRAMATIC_SANITIZERS="$sanitizers"
    cmake --build "$build_dir" --parallel 2 --target "$@"
}

host_test_run() {
    local script="$1"
    shift
    local name
    name="$(basename "$script")"
    if [ "${SUPRAMATIC_VERBOSE_TESTS:-0}" = 1 ]; then
        printf '==> %s\n' "$name"
        "$script" "$@"
        return $?
    fi
    local log_dir="${HOST_TEST_LOG_DIR:-}"
    if [ -z "$log_dir" ]; then
        if [ -n "${build_dir:-}" ] && [ -d "$build_dir" ]; then
            log_dir="$build_dir"
        else
            log_dir="${TMPDIR:-/tmp}"
        fi
    fi
    local log_file
    log_file="$(mktemp "${log_dir%/}/supramatic-test-log.XXXXXX")"
    local start_s=$SECONDS
    local status=0
    "$script" "$@" >"$log_file" 2>&1 || status=$?
    local elapsed_s=$((SECONDS - start_s))
    if [ "$status" -eq 0 ]; then
        rm -f "$log_file"
        printf 'PASS %-32s (%ds)\n' "$name" "$elapsed_s"
        return 0
    fi
    printf 'FAIL %-32s (exit %d, %ds)\n' "$name" "$status" "$elapsed_s" >&2
    if [ -s "$log_file" ]; then
        cat "$log_file" >&2
    fi
    rm -f "$log_file"
    return "$status"
}
