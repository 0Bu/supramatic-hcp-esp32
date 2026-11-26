# ULP kernel handoff

Build a bridge from the signed bundle containing the active resident. It keeps
that resident during app probation and carries the replacement candidate.

```sh
scripts/matter-docker.sh scripts/ci-build-all.sh --transport ulp \
  --resident-bundle dist/ota/verified-source homekit_matter
```

Use `--resident-role candidate` if that bundle's candidate is currently
active. The build outputs `build/homekit_matter_ulp_bridge`.

For an authorized development trial, use `/debug/ulp/migration` to qualify
the same-kernel handoff before trying the candidate. The sole worker switches
during an RTU idle interval with neutral UART coverage. Confirmation requires
fresh matching replies and operator confirmation of the normal drive display.
An invalid retained journal inhibits motion.

After activation, earn fresh restart and scratch-flash proofs before the next
[OTA](OTA.md).
