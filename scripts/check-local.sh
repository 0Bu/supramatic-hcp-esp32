#!/usr/bin/env bash
# Unified local pre-push gate for supramatic-hcp-esp32.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"

firmware_mode=auto
base_ref=""
write_receipt=true
skip_sanitizers=false

while [ "$#" -gt 0 ]; do
    case "$1" in
        --firmware)
            firmware_mode=yes
            shift
            ;;
        --host-only)
            firmware_mode=no
            shift
            ;;
        --base)
            [ "$#" -ge 2 ] || { echo "check-local: --base requires a ref" >&2; exit 2; }
            base_ref="$2"
            shift 2
            ;;
        --no-receipt)
            write_receipt=false
            shift
            ;;
        --skip-sanitizers)
            skip_sanitizers=true
            write_receipt=false
            shift
            ;;
        -h|--help)
            cat <<'EOF'
Usage: scripts/check-local.sh [--firmware | --host-only] [--base <ref>] [--no-receipt] [--skip-sanitizers]

Runs all local verification gates before pushing:
  1. git diff --check
  2. Publication privacy & diff hygiene (check-publication.py + pr_gate_lib.py)
  3. Dependency pin check (fetch-components.py --check)
  4. Contract tests (scripts/run-contract-tests.sh)
  5. C++ formatting check (clang-format-18)
  6. Host mock/logic tests (scripts/run-mock-tests.sh)
  7. Runtime integration tests (scripts/run-runtime-integration-tests.sh)
  8. Linux sanitizer tests (native on Linux, scripts/idf-docker.sh on macOS)
  9. Antigravity hook selftests (tools/agent-hooks/selftest.sh)
 10. Pinned Docker SDK builds + ULP bridge (auto-detected on firmware changes, or --firmware)
EOF
            exit 0
            ;;
        *)
            echo "check-local: unknown option: $1" >&2
            exit 2
            ;;
    esac
done

if [ -z "${CLANG_FORMAT:-}" ] && command -v clang-format-18 >/dev/null 2>&1; then
    export CLANG_FORMAT=clang-format-18
fi

base_args=()
if [ -n "$base_ref" ]; then
    base_args=(--base "$base_ref")
fi

suites=()

echo "==> [1/10] Whitespace & diff markers"
git diff --check
suites+=("diff-check")

echo "==> [2/10] Publication privacy & diff hygiene"
python3 scripts/check-publication.py --index
python3 tools/agent-hooks/pr_gate_lib.py --check-hygiene ${base_args[@]+"${base_args[@]}"}
suites+=("hygiene")

echo "==> [3/10] Pinned component integrity"
if [ ! -f "$root/.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_core/CMakeLists.txt" ]; then
    echo "check-local: .cache/vendor/esp-homekit-sdk missing; run 'python3 scripts/fetch-components.py' first" >&2
    exit 2
fi
python3 scripts/fetch-components.py --check
suites+=("vendor-pins")

echo "==> [4/10] Contract tests"
scripts/run-contract-tests.sh
suites+=("contracts")

echo "==> [5/10] C++ formatting (clang-format-18)"
scripts/run-format-check.sh
suites+=("format")

echo "==> [6/10] Host logic & mock tests"
scripts/run-mock-tests.sh
suites+=("mock-tests")

echo "==> [7/10] Runtime integration tests"
scripts/run-runtime-integration-tests.sh
suites+=("runtime-integration")

echo "==> [8/10] Sanitizer tests (ASan/UBSan/LSan)"
if [ "$skip_sanitizers" = true ]; then
    echo "check-local: sanitizers skipped (--skip-sanitizers); push receipt disabled" >&2
elif [ "$(uname -s)" = Linux ]; then
    scripts/run-sanitizer-tests.sh
    suites+=("sanitizers-linux")
else
    if ! command -v docker >/dev/null 2>&1 || ! docker info >/dev/null 2>&1; then
        echo "check-local: Docker is required on $(uname -s) to run Linux ASan/UBSan/LSan via scripts/idf-docker.sh (start Docker/Colima, or pass --skip-sanitizers for a non-receipt dry run)" >&2
        exit 2
    fi
    scripts/idf-docker.sh scripts/run-sanitizer-tests.sh
    suites+=("sanitizers-linux")
fi

echo "==> [9/10] Antigravity hook selftests"
tools/agent-hooks/selftest.sh
suites+=("hook-selftest")

firmware_needed="$(python3 tools/agent-hooks/pr_gate_lib.py --classify ${base_args[@]+"${base_args[@]}"} | python3 -c 'import json,sys; print("yes" if json.load(sys.stdin)["firmware_relevant"] else "no")')"
run_firmware="$firmware_needed"
if [ "$firmware_mode" = yes ]; then
    run_firmware=yes
elif [ "$firmware_mode" = no ]; then
    run_firmware=no
fi

firmware_checked=false
if [ "$run_firmware" = yes ]; then
    echo "==> [10/10] Pinned Docker SDK builds (bus_only, homekit, homekit_matter, ulp_bridge)"
    scripts/idf-docker.sh scripts/ci-build-all.sh
    scripts/matter-docker.sh scripts/ci-build-all.sh homekit_matter
    bash scripts/ci-build-ulp-bridge.sh
    suites+=("sdk-bus_only" "sdk-homekit" "sdk-homekit_matter" "sdk-ulp_bridge")
    firmware_checked=true
else
    echo "==> [10/10] Pinned Docker SDK builds skipped (no firmware changes; pass --firmware to force)"
fi

head_sha="$(git rev-parse HEAD)"
suites_csv="$(IFS=,; echo "${suites[*]:-}")"

if [ "$write_receipt" = true ]; then
    if [ -n "$(git status --porcelain --untracked-files=no)" ]; then
        echo "check-local: tracked uncommitted changes present; skipping push receipt (commit first, then rerun)" >&2
    else
        python3 tools/agent-hooks/pr_gate_lib.py \
            --write-receipt \
            --head "$head_sha" \
            ${base_args[@]+"${base_args[@]}"} \
            --firmware-checked "$firmware_checked" \
            --suites "$suites_csv"
    fi
fi

echo ""
echo "Ready-to-paste PR checklist for HEAD $head_sha:"
python3 tools/agent-hooks/pr_gate_lib.py \
    --print-checklist \
    --head "$head_sha" \
    ${base_args[@]+"${base_args[@]}"} \
    --firmware-checked "$firmware_checked"
