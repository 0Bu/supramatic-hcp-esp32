# ULP HCP experiment

USB-only AtomS3 Lite + A131 experiment for retained ULP execution, neutral
HCP replies and A/B handoff through software restarts. It provides no door
or lamp command interface and produces no OTA offer.

```sh
scripts/test-ulp-poc.sh
scripts/build-ulp-poc.sh a
scripts/build-ulp-poc.sh b
scripts/sign-ulp-poc.sh /absolute/private/project-key.pem dist/poc/unique-a build/ulp_bridge_a
```

Use `scripts/run-ulp-poc.py --help` for nonce-bound restart, HCP and scratch
trials. `scripts/prepare-ulp-handoff.py --help` describes offline ticket
assembly. Bind tests to the physically confirmed board and exact signed ELF.

For USB installation and recovery, power off the drive and isolate HCP
supply +. Verify a full flash backup and the signed product recovery image.
Preserve NVS and confirm the exact application and boot selection on
readback. Keep raw evidence local. Product OTA follows the
[production handoff contract](../../docs/ULP_KERNEL_OTA.md).
