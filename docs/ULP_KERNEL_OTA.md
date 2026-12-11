# ULP kernel handoff

Build a bridge from the signed bundle containing the active resident. It keeps
that resident during app probation and carries the replacement candidate.
The 0.7.91 resident adds motion capability 3 for single-tick Stop ordering.
When upgrading a device running the 0.7.90 resident, that behavior becomes
available after the new resident is activated. The bridge uses the timing
rules of the active resident at each stage.

```sh
scripts/matter-docker.sh scripts/ci-build-all.sh --transport ulp \
  --resident-bundle dist/ota/verified-source homekit_matter
```

Use `--resident-role candidate` if that bundle's candidate is currently
active. The build outputs `build/homekit_matter_ulp_bridge`.

For an authorized development trial, use `/debug/ulp/migration` (via
`scripts/ulp-migration.py`) to qualify the same-kernel handoff before trying the
candidate. Repeat the same-kernel trial and its confirmation after changing the
bridge application, resident kernel, or resident lifetime. The maximum source
reply gap at takeover must still fit the confirmed baseline for a candidate.
The sole worker switches during an RTU idle interval with neutral
UART coverage. Confirmation requires fresh matching replies and operator
confirmation of the normal drive display (`confirm` after a passing `same` or
`candidate` trial; `recover` after a failed trial). A recognizable migration journal with an invalid checksum or
damaged identifier inhibits motion. First-boot OTA entry into a bridge clears uninitialized legacy
RTC memory when no migration journal was ever written, and migration admission
accepts a steady historical ULP CRC count once 10 seconds of CRC-free bus
traffic are observed.

```sh
python3 scripts/ulp-migration.py http://supramatic-hcp-esp32.local status
python3 scripts/ulp-migration.py http://supramatic-hcp-esp32.local same
python3 scripts/ulp-migration.py http://supramatic-hcp-esp32.local confirm --nonce <8-hex> --confirm-drive NORMAL_NO_07
python3 scripts/ulp-migration.py http://supramatic-hcp-esp32.local candidate
python3 scripts/ulp-migration.py http://supramatic-hcp-esp32.local confirm --nonce <8-hex> --confirm-drive NORMAL_NO_07
python3 scripts/ulp-migration.py http://supramatic-hcp-esp32.local recover --nonce <8-hex> --confirm-drive NORMAL_NO_07
```

Pass `--connect 192.0.2.10` to connect directly to a device IP while keeping the
origin `Host` and `Origin` headers, `--timeout <seconds>` to override the
30-second trial poll window, or `--json` for raw receipt JSON output.

After activation, earn fresh restart and scratch-flash proofs before the next
[OTA](OTA.md).
