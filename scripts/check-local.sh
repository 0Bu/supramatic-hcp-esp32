#!/usr/bin/env bash
# Unified tiered local pre-push gate for supramatic-hcp-esp32.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"

firmware_mode=auto
ulp_bridge_mode=auto
base_ref=""
base_ref_set=false
write_receipt=true
skip_sanitizers=false

while [ "$#" -gt 0 ]; do
    case "$1" in
        --firmware)
            firmware_mode=yes
            shift
            ;;
        --full)
            firmware_mode=yes
            ulp_bridge_mode=yes
            shift
            ;;
        --host-only)
            firmware_mode=no
            ulp_bridge_mode=no
            shift
            ;;
        --base)
            [ "$#" -ge 2 ] || { echo "check-local: --base requires a ref" >&2; exit 2; }
            [ -n "$2" ] || { echo "check-local: --base cannot be empty" >&2; exit 2; }
            base_ref="$2"
            base_ref_set=true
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
Usage: scripts/check-local.sh [--host-only | --firmware | --full] [--base <ref>] [--no-receipt] [--skip-sanitizers]

Runs tiered local verification gates before pushing:
  Tier 1 (always):
    1. git diff --check
    2. Publication privacy (index + unpushed history) & conflict hygiene
    3. Pinned component integrity (auto-fetches .cache/vendor when missing)
    4. Contract tests (scripts/run-contract-tests.sh)
    5. Antigravity hook selftests (tools/agent-hooks/selftest.sh)
  Tier 2 (auto when host/UI/firmware code changes, or with --firmware/--full):
    6. C++ formatting check (clang-format-18)
    7. Host logic/mock tests (scripts/run-mock-tests.sh)
    8. Runtime integration tests (scripts/run-runtime-integration-tests.sh)
    9. Linux sanitizers (ASan/UBSan/LSan via scripts/idf-docker.sh on macOS)
  Tier 2 Firmware (auto when firmware files change, or with --firmware/--full):
   10. Pinned Docker SDK builds: bus_only, homekit, and product homekit_matter (--transport ulp)
  Tier 3 ULP Bridge (auto on ULP/OTA/profile/partition/toolchain changes, or with --full):
   11. UART homekit_matter build + scripts/ci-build-ulp-bridge.sh
EOF
            exit 0
            ;;
        *)
            echo "check-local: unknown option: $1" >&2
            exit 2
            ;;
    esac
done

base_args=()
resolved_base=""
if [ "$base_ref_set" = "true" ]; then
    base_args=(--base "$base_ref")
    resolved_base="$base_ref"
elif git rev-parse --verify --quiet origin/main >/dev/null 2>&1; then
    resolved_base="origin/main"
elif git rev-parse --verify --quiet main >/dev/null 2>&1; then
    resolved_base="main"
else
    echo "check-local: cannot resolve origin/main or main; pass --base <ref>" >&2
    exit 2
fi

head_sha="$(git rev-parse --verify HEAD)"
suites=()

if [ "$write_receipt" = true ]; then
    if [ -n "$(git status --porcelain --untracked-files=no)" ]; then
        echo "check-local: note: tracked uncommitted changes present; running checks without writing a push receipt (commit first, then rerun)" >&2
    elif [ -n "$(git status --porcelain)" ]; then
        echo "check-local: note: untracked files present; committing them later will change HEAD and require a fresh receipt" >&2
    fi
fi

echo "==> [Tier 1: 1/5] Whitespace & diff markers"
git diff --check
suites+=("diff-check")

echo "==> [Tier 1: 2/5] Publication privacy (index + history) & conflict hygiene"
python3 scripts/check-publication.py --index --show-paths
if [ -n "$resolved_base" ] && [ "$(git rev-list --count "${resolved_base}..HEAD")" -gt 0 ]; then
    python3 scripts/check-publication.py --history HEAD --exclude "$resolved_base" --show-paths
fi
python3 tools/agent-hooks/pr_gate_lib.py --check-hygiene ${base_args[@]+"${base_args[@]}"}
suites+=("hygiene")

echo "==> [Tier 1: 3/5] Pinned component integrity"
if [ ! -f "$root/.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_core/CMakeLists.txt" ]; then
    echo "check-local: fetching pinned vendor components into .cache/vendor"
    python3 scripts/fetch-components.py
fi
python3 scripts/fetch-components.py --check
scripts/verify-vendored-esptool-js.sh --source
suites+=("vendor-pins")

echo "==> [Tier 1: 4/5] Contract tests"
scripts/run-contract-tests.sh
suites+=("contracts")

echo "==> [Tier 1: 5/5] Antigravity hook selftests"
tools/agent-hooks/selftest.sh
suites+=("hook-selftest")

classify_json="$(python3 tools/agent-hooks/pr_gate_lib.py --classify ${base_args[@]+"${base_args[@]}"})"
read -r host_code_needed firmware_needed ulp_bridge_needed <<<"$(
    printf '%s' "$classify_json" | python3 -c '
import json, sys
d = json.load(sys.stdin)
print(
    "yes" if d["host_code_checks"] else "no",
    "yes" if d["firmware_relevant"] else "no",
    "yes" if d["ulp_bridge_required"] else "no",
)'
)"

run_host_code="$host_code_needed"
run_firmware="$firmware_needed"
run_ulp_bridge="$ulp_bridge_needed"

if [ "$firmware_mode" = yes ]; then
    run_host_code=yes
    run_firmware=yes
elif [ "$firmware_mode" = no ]; then
    run_firmware=no
    run_ulp_bridge=no
fi

if [ "$ulp_bridge_mode" = yes ]; then
    run_host_code=yes
    run_firmware=yes
    run_ulp_bridge=yes
elif [ "$ulp_bridge_mode" = no ]; then
    run_ulp_bridge=no
fi

sanitizers_checked=false
if [ "$run_host_code" = yes ]; then
    echo "==> [Tier 2: 1/4] C++ formatting (clang-format-18)"
    scripts/run-format-check.sh
    suites+=("format")

    echo "==> [Tier 2: 2/4] Host logic & mock tests"
    scripts/run-mock-tests.sh
    suites+=("mock-tests")

    echo "==> [Tier 2: 3/4] Runtime integration tests"
    scripts/run-runtime-integration-tests.sh
    suites+=("runtime-integration")

    echo "==> [Tier 2: 4/4] Sanitizer tests (ASan/UBSan/LSan)"
    if [ "$skip_sanitizers" = true ]; then
        echo "check-local: sanitizers skipped (--skip-sanitizers); push receipt disabled" >&2
    elif [ "$(uname -s)" = Linux ]; then
        scripts/run-sanitizer-tests.sh
        suites+=("sanitizers-linux")
        sanitizers_checked=true
    else
        if ! command -v docker >/dev/null 2>&1 || ! docker info >/dev/null 2>&1; then
            echo "check-local: Docker is required on $(uname -s) to run Linux ASan/UBSan/LSan via scripts/idf-docker.sh (start Docker/Colima, or pass --skip-sanitizers for a non-receipt dry run)" >&2
            exit 2
        fi
        scripts/idf-docker.sh scripts/run-sanitizer-tests.sh
        suites+=("sanitizers-linux")
        sanitizers_checked=true
    fi
else
    echo "==> [Tier 2] Host C++/UI/runtime & sanitizer suites skipped (only docs, contracts, CI, or agent config changed)"
fi

firmware_checked=false
if [ "$run_firmware" = yes ]; then
    echo "==> [Tier 2 Firmware] Pinned Docker SDK builds (bus_only, homekit, homekit_matter --transport ulp)"
    scripts/idf-docker.sh scripts/ci-build-all.sh
    scripts/matter-docker.sh scripts/ci-build-all.sh --transport ulp homekit_matter
    suites+=("sdk-bus_only" "sdk-homekit" "sdk-homekit_matter_ulp")
    firmware_checked=true
elif [ "$firmware_mode" = no ]; then
    echo "==> [Tier 2 Firmware] Pinned Docker SDK builds skipped by --host-only"
else
    echo "==> [Tier 2 Firmware] Pinned Docker SDK builds skipped (no firmware changes; pass --firmware to force)"
fi

ulp_bridge_checked=false
if [ "$run_ulp_bridge" = yes ]; then
    echo "==> [Tier 3 Full] UART homekit_matter & ULP bridge verification (ci-build-ulp-bridge.sh)"
    scripts/matter-docker.sh scripts/ci-build-all.sh homekit_matter
    bash scripts/ci-build-ulp-bridge.sh
    suites+=("sdk-homekit_matter" "sdk-ulp_bridge")
    ulp_bridge_checked=true
else
    echo "==> [Tier 3 Full] ULP bridge & UART homekit_matter builds skipped (pass --full to force)"
fi

if [ "$(git rev-parse --verify HEAD)" != "$head_sha" ]; then
    echo "check-local: HEAD changed during verification; rerun checks on the new commit" >&2
    exit 1
fi
suites_csv="$(IFS=,; echo "${suites[*]:-}")"

if [ "$write_receipt" = true ]; then
    if [ -n "$(git status --porcelain --untracked-files=no)" ]; then
        echo "check-local: tracked uncommitted changes present; skipping push receipt (commit first, then rerun)" >&2
    else
        python3 tools/agent-hooks/pr_gate_lib.py \
            --write-receipt \
            --head "$head_sha" \
            ${base_args[@]+"${base_args[@]}"} \
            --sanitizers-checked "$sanitizers_checked" \
            --firmware-checked "$firmware_checked" \
            --ulp-bridge-checked "$ulp_bridge_checked" \
            --suites "$suites_csv"
    fi
fi

echo ""
echo "Ready-to-paste PR checklist for HEAD $head_sha:"
python3 tools/agent-hooks/pr_gate_lib.py \
    --print-checklist \
    --head "$head_sha" \
    ${base_args[@]+"${base_args[@]}"} \
    --sanitizers-checked "$sanitizers_checked" \
    --firmware-checked "$firmware_checked" \
    --ulp-bridge-checked "$ulp_bridge_checked"
