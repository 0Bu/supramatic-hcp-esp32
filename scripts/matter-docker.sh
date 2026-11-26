#!/usr/bin/env bash
# The optional hybrid profile uses the same IDF version and immutable Matter SDK.
# No USB devices or host network are exposed to this build container.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
[ "$#" -gt 0 ] || { echo 'usage: matter-docker.sh <command> [arguments...]' >&2; exit 2; }
image="espressif/esp-matter:$(cat "$root/esp-matter-toolchain.txt")"
printf 'matter-docker: %s (1.5 CPU, 1800 MiB)\n' "$image" >&2
exec docker run --rm -i --cpus 1.5 --memory 1800m \
    -u "$(id -u):$(id -g)" -e HOME=/tmp \
    -e IDF_CCACHE_ENABLE=0 -e CCACHE_DISABLE=1 \
    -v "$root:/project" -w /project "$image" \
    bash -c '
        export SUPRAMATIC_REAL_NINJA="$(command -v ninja)"
        mkdir -p /tmp/supramatic-tools
        cp /project/scripts/matter-ninja.sh /tmp/supramatic-tools/ninja
        export PATH="/tmp/supramatic-tools:$PATH"
        cd /project
        exec "$@"
    ' -- "$@"
