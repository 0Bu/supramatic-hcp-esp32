#!/usr/bin/env bash
# Offline real-browser UI checks; no USB, device network, signing or firmware writes.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
module="$root/.cache/ui-browser-runtime/node_modules/playwright/package.json"
if [ ! -f "$module" ] || ! node -e 'if (require(process.argv[1]).version !== "1.65.1") process.exit(1)' "$module"; then
    echo 'Install the test runtime first: npm install --prefix .cache/ui-browser-runtime --cache .cache/npm-browser --ignore-scripts --no-audit --no-fund playwright@1.65.1' >&2
    exit 1
fi
image='mcr.microsoft.com/playwright:v1.65.1-noble@sha256:1507cbfc550a63a6b7396791ca4f00df17beb56342d2447b3f106c306f525579'
docker run --rm --network none --cpus 1.5 --memory 1100m --shm-size 256m \
    --user "$(id -u):$(id -g)" -e HOME=/tmp \
    -e SUPRAMATIC_PLAYWRIGHT_MODULE=/project/.cache/ui-browser-runtime/node_modules/playwright/index.mjs \
    -v "$root:/project" -w /project "$image" node test/home_ui.browser.mjs
