---
name: hcp-motion-audit
description: >-
  Conditional safety audit for changes touching HCP RTU/UAP1 framing, door/light
  motion/position admission, HomeKit/Matter control adapters, POST /motion, or OTA inhibit.
---

# HCP Motion Audit

Required read-only safety audit whenever a change touches HCP protocol/motion/position logic, `main/hcp_bus*`, `main/hcp_ulp*`, `main/homekit_adapter*`, `main/matter_setup*`, `main/ota.cpp`, `main/provisioning.cpp`, or `main/www/ui.html`.

## Steps

1. Run an independent read-only review with `hcp_motion_safety_reviewer` against the exact diff (`main...HEAD` + working tree).
2. Confirm every invariant directly in code and host tests (`test/test_garage_commands.cpp`, `test/test_hcp_runtime.cpp`, `test/test_ota_runtime.cpp`, `test/home_ui.test.mjs`):
   - Sole HCP bus owner (Core 1 / ULP resident core); bounded intent submission only.
   - Fresh valid drive feedback required for motion, position, and light commands; inserted only into matching status poll; expires cleanly; never retried automatically.
   - Opposing command stops a travelling door (no mid-travel reversal); 500 ms stop-lock and 1 s settle after stop preserved.
   - Unknown state and obstruction remain unavailable/null; no fabricated position or obstruction values.
   - Motion inhibited during OTA upload, flash probes, reboot, and probation while neutral bus replies continue.
   - `POST /motion` enforces fault, Host/Origin, strict form bounds, and `X-Setup-Token` checks.
3. Only when clean (and after `scripts/run-mock-tests.sh` / `scripts/run-sanitizer-tests.sh` pass), emit:
   `- [x] \`$hcp-motion-audit\` clean @ <40-hex-head-sha>`
   Note explicitly that real connected-drive timing still requires physical operator acceptance.
