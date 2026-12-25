# HCP Motion-Safety Checklist (`$hcp-motion-audit`)

Use for changes touching HCP protocol/motion/position logic, `main/hcp_bus*`, `main/hcp_ulp*`, `main/ulp/`, `main/ulp_flash_probe.cpp`, `main/ulp_update_guard.cpp`, `main/homekit_adapter*`, `main/matter_setup*`, `main/ota.cpp`, `main/provisioning.cpp`, or `main/www/ui.html`.

Inspect the diff against `main/logic/{door_receipt,door_target,garage_commands,garage_state,hcp_rtu,hcp_uap1,homekit_mapping,light_target,matter_closure_mapping,ulp_continuation}.hpp`, adapter code, and host tests (`test/test_garage_commands.cpp`, `test/test_hcp_runtime.cpp`, `test/test_ota_runtime.cpp`, `test/home_ui.test.mjs`):

- **Sole bus owner**: Core 1 / ULP resident core owns HCP2; Matter (EP1 lamp, EP2 Closure, EP3 ClosurePanel), native HAP `GarageDoorOpener`, HTTP (`POST /motion`), and setup submit bounded intents only.
- **Freshness & no retry**: Motion, position, and light commands require fresh valid drive feedback (`motion_feedback_valid`, `bus_contact_fresh`, `observation_fresh` on `light_valid`/`last_light_us`), insert only into matching status polls, expire cleanly, and never retry automatically.
- **No mid-travel reversal**: An opposing command stops a travelling door; 500 ms stop-lock and 1 s post-stop settle remain enforced.
- **No fabricated telemetry**: Unknown state and obstruction stay unavailable/null.
- **OTA inhibit**: Motion is inhibited during OTA upload, flash/HTTPS probes, reboot, and probation while neutral bus replies continue; transport faults preserve safety barriers without replaying motion.
- **HTTP/UI bounds**: `POST /motion` enforces LAN fault, Host/Origin, strict form bounds, and `X-Setup-Token` checks; UI controls match the safety model.

Report prioritized findings (`P1`/`P2`/`P3`) with file, line, cause, impact, and evidence. Note explicitly that connected-drive timing acceptance cannot be proved by static review or host tests.
