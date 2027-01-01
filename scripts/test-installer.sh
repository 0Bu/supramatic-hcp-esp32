#!/usr/bin/env bash
# Execute the delivered installer modules (flasher and device check) under Node.js.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
node -e 'if (Number(process.versions.node.split(".")[0]) < 22) { console.error("Installer tests require Node.js 22 or newer"); process.exit(1); }'
node --test --test-timeout=60000 "$root/test/esp_serial_flasher.test.mjs" "$root/test/web_installer.test.mjs" "$root/test/matter_setup.test.mjs" "$root/test/setup_card.test.mjs"
