# Build-Contract Checklist

Use when `Makefile`, `CMakeLists.txt`, `profiles/`, `partitions.csv`, `scripts/`, `dependencies.lock*`, `tools/agent-hooks/`, or `.github/workflows/` change.

Verify these repository contracts:

- **Target & hardware**: `esp32s3` with `atoms3_lite_a131` only; no XIAO profile or board-probing fallback.
- **Profile boundaries**: `bus_only`, `homekit`, `homekit_matter` (UART and ULP) preserve their feature checks (`check-target-build.py`, `check-wifi-policy-link.py`, `check-product-ulp.py`, `ci-build-ulp-bridge.sh`, `profiles/*/sdkconfig.defaults`).
- **Pinned toolchains & locks**: `esp-idf-toolchain.txt` (`v5.5.5`), `esp-matter-toolchain.txt`, `dependencies.lock.json`, `dependencies.lock.homekit`, `dependencies.lock.homekit_matter`, and container limits (`1.5` CPU / `1800 MiB`) remain pinned.
- **Partitions & signing isolation**: `partitions.csv` offsets/sizes stay intact; `scripts/sign-ota.sh` and `scripts/ota-artifact.py` mount private keys read-only with `--network none` and validate RSA-PSS signatures against `security/ota-public-key.txt`; security-sensitive commands stay outside `Makefile`.
- **Workflows**: `.github/workflows/pr-policy.yml` stays inert on the trusted base commit and preserves `check_renovate_maintenance` compatibility; `.github/workflows/build.yml` keeps PRs on `mechanical_gates` and full SDK/ULP builds on `main` and `workflow_dispatch`.
