#!/usr/bin/env bash
# Run inside the pinned IDF container. Builds local diagnostics, never a release.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"
board=atoms3_lite_a131
transport=uart
if [ "${1:-}" = --transport ]; then
    [ "$#" -ge 2 ] || { echo 'ci-build-all: --transport needs a value' >&2; exit 2; }
    transport="$2"
    shift 2
fi
case "$transport" in uart|ulp) ;; *) echo 'Unsupported HCP transport' >&2; exit 2 ;; esac
resident_bundle=""
resident_role=source
if [ "${1:-}" = --resident-bundle ]; then
    [ "$#" -ge 2 ] || { echo 'ci-build-all: --resident-bundle needs a value' >&2; exit 2; }
    resident_bundle="$(cd "$2" && pwd)"
    [ "$transport" = ulp ] || { echo 'ci-build-all: a bridge requires ULP' >&2; exit 2; }
    shift 2
fi
if [ "${1:-}" = --resident-role ]; then
    [ "$#" -ge 2 ] || { echo 'ci-build-all: --resident-role needs a value' >&2; exit 2; }
    resident_role="$2"
    case "$resident_role" in source|candidate) ;; *) echo 'Unsupported resident role' >&2; exit 2 ;; esac
    shift 2
fi
if [ "${1:-}" = --board ]; then
    [ "$#" -ge 2 ] || { echo 'ci-build-all: --board needs a value' >&2; exit 2; }
    board="$2"
    shift 2
fi
case "$board" in
    atoms3_lite_a131) ;;
    *) echo "ci-build-all: unsupported board: $board" >&2; exit 2 ;;
esac
profiles=(bus_only homekit)
if [ "$#" -gt 0 ]; then
    profiles=()
    for profile in "$@"; do
        case "$profile" in
            bus_only|homekit|homekit_matter) profiles+=("$profile") ;;
            *) echo "ci-build-all: unsupported profile: $profile" >&2; exit 2 ;;
        esac
    done
fi
actual_idf="$(idf.py --version)"
expected_idf="$(scripts/idf-version.sh)"
case "$actual_idf" in
    "ESP-IDF $expected_idf"|"ESP-IDF $expected_idf"-*) ;;
    *) echo "ci-build-all: expected $expected_idf, got $actual_idf" >&2; exit 1 ;;
esac
for profile in "${profiles[@]}"; do
    build_dir="build/$profile"
    if [ "$transport" = ulp ]; then build_dir="build/${profile}_ulp"; fi
    if [ -n "$resident_bundle" ]; then
        [ "$profile" = homekit_matter ] || { echo 'ci-build-all: a bridge requires homekit_matter' >&2; exit 2; }
        build_dir="build/${profile}_ulp_bridge"
    fi
    printf 'Building esp32s3 / %s / %s\n' "$board" "$profile"
    lock_before="$(python3 scripts/check-managed-lock.py --profile "$profile" --fingerprint)"
    # Generated configs are disposable; change committed defaults, never stale
    # menuconfig output from another dependency graph/profile.
    rm -f "$build_dir/sdkconfig" "$build_dir/sdkconfig.old"
    defaults="sdkconfig.defaults;profiles/$profile/sdkconfig.defaults"
    if [ "$profile" = homekit_matter ]; then
        defaults="sdkconfig.defaults;profiles/homekit/sdkconfig.defaults;profiles/homekit_matter/sdkconfig.defaults"
        if [ -z "${ESP_MATTER_PATH:-}" ] || [ ! -e "$ESP_MATTER_PATH/.git" ] || \
           [ ! -e "$ESP_MATTER_PATH/connectedhomeip/connectedhomeip/.git" ]; then
            echo 'ci-build-all: ESP_MATTER_PATH and Matter/CHIP git metadata are required to verify dependencies.lock.json' >&2
            exit 1
        fi
        actual_matter="$(git -c safe.directory='*' -C "$ESP_MATTER_PATH" rev-parse HEAD)"
        actual_chip="$(git -c safe.directory='*' -C "$ESP_MATTER_PATH/connectedhomeip/connectedhomeip" rev-parse HEAD)"
        python3 - "$actual_matter" "$actual_chip" <<'PY'
import json, sys
from pathlib import Path
matter = json.loads(Path("dependencies.lock.json").read_text())["matter"]
if sys.argv[1] != matter["esp_matter_commit"]:
    sys.exit(f"ci-build-all: esp-matter commit drift: image={sys.argv[1]} lock={matter['esp_matter_commit']}")
if sys.argv[2] != matter["chip_commit"]:
    sys.exit(f"ci-build-all: connectedhomeip commit drift: image={sys.argv[2]} lock={matter['chip_commit']}")
PY
    fi
    if [ "$transport" = ulp ]; then defaults="$defaults;profiles/ulp/sdkconfig.defaults"; fi
    idf.py -B "$build_dir" \
        -DIDF_TARGET=esp32s3 \
        "-DSUPRAMATIC_PROFILE=$profile" \
        "-DSUPRAMATIC_BOARD=$board" \
        "-DSUPRAMATIC_HCP_TRANSPORT=$transport" \
        "-DSUPRAMATIC_ULP_RESIDENT_BUNDLE=$resident_bundle" \
        "-DSUPRAMATIC_ULP_RESIDENT_ROLE=$resident_role" \
        "-DSDKCONFIG_DEFAULTS=$defaults" \
        "-DSDKCONFIG=$build_dir/sdkconfig" reconfigure
    cmake --build "$build_dir" --parallel 2
    lock_after="$(python3 scripts/check-managed-lock.py --profile "$profile" --fingerprint)"
    [ "$lock_before" = "$lock_after" ] || {
        echo 'ci-build-all: normal build rewrote dependency resolution' >&2; exit 1;
    }
    if [ "$profile" = bus_only ]; then
        enabled=SUPRAMATIC_HCP_RESPONDER
        disabled=SUPRAMATIC_HOMEKIT
    else
        enabled=SUPRAMATIC_HOMEKIT
        disabled=SUPRAMATIC_HOMEKIT_PROBE
    fi
    grep -qx 'CONFIG_SUPRAMATIC_HCP_RESPONDER=y' "$build_dir/sdkconfig"
    grep -qx "CONFIG_$enabled=y" "$build_dir/sdkconfig" || {
        echo "ci-build-all: $profile did not enable $enabled" >&2
        exit 1
    }
    if grep -qx "CONFIG_$disabled=y" "$build_dir/sdkconfig"; then
        echo "ci-build-all: $profile unexpectedly enabled $disabled" >&2
        exit 1
    fi
    python3 scripts/check-target-build.py "$profile" --board "$board" --build-dir "$build_dir"
    if [ "$profile" != bus_only ]; then
        python3 scripts/check-rtc-abi.py "$build_dir/supramatic-hcp-esp32.elf"
        python3 scripts/check-wifi-policy-link.py "$build_dir" "$profile"
    fi
done
