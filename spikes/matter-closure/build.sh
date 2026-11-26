#!/usr/bin/env bash
# Build the Matter closure spike in the pinned esp-matter image. Never flashes hardware.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
image="espressif/esp-matter:release-v1.6_idf_v5.5.4"
docker image inspect --format 'esp-matter image: {{index .RepoDigests 0}}' "$image"
exec docker run --rm --cpus 4 --memory 6g \
    -u "$(id -u):$(id -g)" -e HOME=/tmp \
    -v "$root:/project" -w /project/spikes/matter-closure \
    "$image" bash -c 'p=/project/spikes/matter-closure; idf.py -C "$p" -B "$p/build" set-target esp32s3 &&
        idf.py -C "$p" -B "$p/build" build'
