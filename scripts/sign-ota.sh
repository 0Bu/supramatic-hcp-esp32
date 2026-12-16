#!/usr/bin/env bash
# Separate signing step: the private key is a read-only mount, with network disabled.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [ "$#" -lt 2 ]; then echo 'usage: sign-ota.sh /absolute/private-key.pem relative/output-directory [--profile homekit_matter] [--build-dir relative/build]' >&2; exit 2; fi
key="$1"
output="$2"
shift 2
case "$key" in
    /*) ;;
    *) echo 'Signing key must be an absolute path' >&2; exit 2 ;;
esac
[ -f "$key" ] || { echo 'Signing key is not a regular file' >&2; exit 1; }
canonical_root="$(cd "$root" && pwd -P)"
canonical_key="$(cd "$(dirname "$key")" && printf '%s/%s\n' "$(pwd -P)" "$(basename "$key")")"
case "$canonical_key" in
    "$canonical_root"|"$canonical_root"/*)
        echo 'Signing key must be outside the repository' >&2
        exit 1
        ;;
esac
profile=homekit_matter
next_profile=false
for argument in "$@"; do
    if [ "$next_profile" = true ]; then
        profile="$argument"
        next_profile=false
    elif [ "$argument" = --profile ]; then
        next_profile=true
    elif [[ "$argument" == --profile=* ]]; then
        profile="${argument#--profile=}"
    fi
done
runner=(python3 scripts/ota-artifact.py)
case "$profile" in
    homekit) image="$("$root/scripts/idf-version.sh" --image)" ;;
    homekit_matter)
        pin="$(tr -d '\r\n' < "$root/esp-matter-toolchain.txt")"
        if [[ ! "$pin" =~ ^[A-Za-z0-9._-]+@sha256:[0-9a-f]{64}$ ]] || [[ "${pin##*:}" =~ ^0{64}$ ]]; then
            echo 'sign-ota: invalid esp-matter-toolchain.txt pin' >&2
            exit 1
        fi
        image="ghcr.io/0bu/esp-matter:$pin"
        # The stale-build check needs the exact SDK paths and Ninja used by the build.
        runner=(bash -c '
            export SUPRAMATIC_REAL_NINJA="$(command -v ninja)"
            mkdir -p /tmp/supramatic-tools
            cp /project/scripts/matter-ninja.sh /tmp/supramatic-tools/ninja
            export PATH="/tmp/supramatic-tools:$PATH"
            cd /project
            exec python3 scripts/ota-artifact.py "$@"
        ' --)
        ;;
    *) echo 'Unsupported signing profile' >&2; exit 2 ;;
esac
exec docker run --rm -i --network none --cpus 1.5 --memory 1800m \
    -u "$(id -u):$(id -g)" -e HOME=/tmp -v "$root:/project" \
    -v "$key:/run/secrets/project-ota.pem:ro" -w /project "$image" \
    "${runner[@]}" --key /run/secrets/project-ota.pem --output-dir "$output" "$@"
