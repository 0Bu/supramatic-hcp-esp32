#!/usr/bin/env bash
# Sign the isolated neutral UART reference, never flash or offer it via OTA.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
[ "$#" -eq 2 ] || { echo 'usage: sign-reference-capture.sh /absolute/key.pem dist/poc/unique-build' >&2; exit 2; }
key="$1"
[ -f "$key" ] || exit 1
image="$("$root/scripts/idf-version.sh" --image)"
exec docker run --rm --network none --cpus 1.5 --memory 1800m \
    -u "$(id -u):$(id -g)" -e HOME=/tmp -v "$root:/project" \
    -v "$key:/run/secrets/project-ota.pem:ro" -w /project "$image" \
    python3 scripts/reference-capture-artifact.py --key /run/secrets/project-ota.pem --output-dir "$2"
