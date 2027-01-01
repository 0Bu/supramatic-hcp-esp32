# Build, test and install

Use Docker, Python 3, CMake, a C++17 compiler, clang-format 18 and Node.js 22+.
The wrappers pull pinned multi-arch GHCR mirrors (`ghcr.io/0bu/idf` and `ghcr.io/0bu/esp-matter`, synced via `.github/workflows/mirror-sdk-images.yml`) for ESP-IDF 5.5.5 and ESP-Matter. Fetching verifies the
pinned vendor archives and patches. Use `--check` to verify cached sources offline.

The release source archive includes the build scripts and exact external source
references in `dependencies.lock.json` (ESP HomeKit SDK), `esp-idf-toolchain.txt`,
`esp-matter-toolchain.txt` (including connectedhomeip), and `dependencies.lock.*`
(ESP Component Registry).

The `Makefile` provides a thin GNU Make 3.81+ facade (`make help`) over the
repository wrappers while keeping security-sensitive signing, OTA upload, and
installer commands explicit and unchained:

```sh
make check              # scripts/check-local.sh (auto Tier 1 / Tier 2 / Tier 3 by changed files)
make check-host         # scripts/check-local.sh --host-only (host + Docker sanitizers)
make check-full         # scripts/check-local.sh --full (adds 3-profile SDK & ULP bridge builds)
make test               # fast host suite (contracts, hook selftests, mocks, runtime & UI)
make test-runtime SUITE="ota syslog"   # single-suite iteration
make format             # clang-format-18 in-place formatting on first-party C/C++
make hooks              # enable repository .githooks/
```

Individual underlying scripts:

```sh
python3 scripts/fetch-components.py
scripts/run-contract-tests.sh
scripts/run-format-check.sh
scripts/run-mock-tests.sh
scripts/run-runtime-integration-tests.sh
scripts/idf-docker.sh scripts/run-sanitizer-tests.sh
tools/agent-hooks/selftest.sh
```

Pull requests run `mechanical_gates` (privacy, vendored `esp-flasher-stub` source verification, contracts, hook selftests, formatting, host mocks, runtime integration tests, and sanitizers) plus `pr-policy.yml` (`gates`) without re-running heavy Docker SDK compilation; full SDK builds and ULP bridge verification run locally via `scripts/check-local.sh` and in CI on `push` to `main` and `workflow_dispatch`. See [Agent setup](AGENT_SETUP.md) and [Contributing](../CONTRIBUTING.md).

Run SDK builds sequentially because they share the component manager directory.
UART is the default. `homekit_matter` is the product profile. `bus_only` and
`homekit` are development profiles.

```sh
make build-dev          # scripts/idf-docker.sh scripts/ci-build-all.sh bus_only homekit
make build-uart         # scripts/matter-docker.sh scripts/ci-build-all.sh homekit_matter
make build              # scripts/matter-docker.sh scripts/ci-build-all.sh --transport ulp homekit_matter
```

For a live update, [check device admission](OTA.md) before building.
Use the matching build directory in both commands below. The private signing
key must match the [project trust anchor](../security/README.md).

```sh
scripts/sign-ota.sh "$OTA_SIGNING_KEY_FILE" dist/ota/unique \
  --profile homekit_matter --build-dir build/homekit_matter_ulp
scripts/matter-docker.sh python3 scripts/verify-ota-artifact.py dist/ota/unique
python3 scripts/serve-installer.py --profile homekit_matter \
  --build-dir build/homekit_matter_ulp --artifact-dir dist/ota/unique
```

Open `http://127.0.0.1:8765/` in Chrome or Edge for Web Serial.
Use USB for [initial installation or recovery](PROVISIONING.md).
For an active ULP kernel change, see [kernel handoff](ULP_KERNEL_OTA.md).
