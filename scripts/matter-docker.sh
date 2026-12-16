#!/usr/bin/env bash
# The optional hybrid profile uses the same IDF version and immutable Matter SDK.
# No USB devices or host network are exposed to this build container.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
[ "$#" -gt 0 ] || { echo 'usage: matter-docker.sh <command> [arguments...]' >&2; exit 2; }
pin="$(tr -d '\r\n' < "$root/esp-matter-toolchain.txt")"
if [[ ! "$pin" =~ ^[A-Za-z0-9._-]+@sha256:[0-9a-f]{64}$ ]]; then
    echo 'matter-docker: expected <tag>@sha256:<64 lowercase hex>' >&2
    exit 1
fi
image="ghcr.io/0bu/esp-matter:$pin"
cpus=1.5
memory=1800m
ci_build=0
if [[ ${SUPRAMATIC_CI_BUILD:-0} == 1 ]]; then
    cpus=2
    memory=5g
    ci_build=1
fi
printf 'matter-docker: %s (%s CPUs, %s memory)\n' "$image" "$cpus" "$memory" >&2
exec docker run --rm -i --cpus "$cpus" --memory "$memory" \
    -u "$(id -u):$(id -g)" -e HOME=/tmp \
    -e IDF_CCACHE_ENABLE=0 -e CCACHE_DISABLE=1 -e "SUPRAMATIC_CI_BUILD=$ci_build" \
    -v "$root:/project" -w /project "$image" \
    bash -c '
        export SUPRAMATIC_REAL_NINJA="$(command -v ninja)"
        mkdir -p /tmp/supramatic-tools
        cp /project/scripts/matter-ninja.sh /tmp/supramatic-tools/ninja
        export PATH="/tmp/supramatic-tools:$PATH"
        cd /project
        exec "$@"
    ' -- "$@"
