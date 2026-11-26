#!/usr/bin/env bash
# Same immutable IDF image for local/CI builds; this wrapper never flashes hardware.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
image="$("$root/scripts/idf-version.sh" --image)"
if [ "$#" -eq 0 ]; then
    echo 'usage: idf-docker.sh <command> [arguments...]' >&2
    exit 2
fi
cpus=1.5
memory=1800m
if [[ ${SUPRAMATIC_CI_BUILD:-0} == 1 ]]; then
    cpus=2
    memory=5g
fi
printf 'idf-docker: %s (%s CPUs, %s memory)\n' "$image" "$cpus" "$memory" >&2
tty_flags=()
if [ -t 0 ] && [ -t 1 ]; then tty_flags=(-it); fi
exec docker run --rm ${tty_flags[@]+"${tty_flags[@]}"} \
    --cpus "$cpus" --memory "$memory" \
    -u "$(id -u):$(id -g)" -e HOME=/tmp \
    -e IDF_CCACHE_ENABLE=0 -e CCACHE_DISABLE=1 \
    -v "$root:/project" -w /project \
    "$image" "$@"
