#!/usr/bin/env bash
# USB-only PoC artifact. Does not alter the product installer or OTA offer.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
[ "$#" -ge 2 ] && [ "$#" -le 3 ] || { echo 'usage: sign-ulp-poc.sh /absolute/private-key.pem dist/poc/unique-build [build-directory]' >&2; exit 2; }
key="$1"
output="$2"
[ -f "$key" ] || { echo 'Signing key is not a regular file' >&2; exit 1; }
image="$("$root/scripts/idf-version.sh" --image)"
exec docker run --rm --network none --cpus 1.5 --memory 1800m \
    -u "$(id -u):$(id -g)" -e HOME=/tmp -v "$root:/project" \
    -v "$key:/run/secrets/project-ota.pem:ro" -w /project "$image" \
    python3 scripts/ulp-poc-artifact.py --key /run/secrets/project-ota.pem --output-dir "$output" \
    --build-dir "${3:-build/ulp_bridge_a}"
