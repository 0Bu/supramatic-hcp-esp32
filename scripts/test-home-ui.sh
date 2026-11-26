#!/usr/bin/env bash
# Execute the delivered home-network UI script with deterministic DOM/fetch/network adapters.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
node -e 'if (Number(process.versions.node.split(".")[0]) < 22) { console.error("UI tests require Node.js 22 or newer"); process.exit(1); }'
node --test "$root/test/home_ui.test.mjs"
