# Contributing

Contributions are welcome via pull requests against `main`.

## Language and Privacy

- Write all code, comments, documentation, commit messages, and PR descriptions in English.
- Never commit or paste private IP addresses, real MAC/BSSID addresses, HomeKit/Matter pairing codes or QR payloads, Wi-Fi credentials, private keys, or raw NVS/coredump files.
- Use RFC 5737 documentation IP addresses (such as `192.0.2.10`) in docs and examples.

## Local Checks

Before opening a pull request, enable the repository Git hooks (`make hooks`) and run the host-side or full check suite:

```sh
make check-host   # scripts/check-local.sh --host-only (privacy, contracts, hooks, format, mocks, runtime, sanitizers)
make check-full   # scripts/check-local.sh --full (adds 3-profile ESP-IDF / ESP-Matter Docker builds and ULP bridge)
```

Run `make help` or see [docs/BUILD.md](docs/BUILD.md) for prerequisites and individual targets.

## Pull Request CI

- On pull requests, GitHub Actions runs `mechanical_gates` (publication privacy, contract tests, hook selftests, `clang-format-18`, host mocks, runtime integration tests, and ASan/UBSan/LSan sanitizers) and `pr-policy.yml` (`gates`, checking PR metadata and incoming Git objects for privacy).
- Full ESP32-S3 / ESP-Matter Docker SDK builds and ULP bridge checks run locally and on `push` to `main`.
- Fork pull requests do **not** require maintainer Antigravity SHA-bound PR body stamps; same-repository maintainer pull requests include them per [docs/AGENT_SETUP.md](docs/AGENT_SETUP.md).
- Keep host, sanitizer, SDK build, USB, and connected-drive test evidence clearly separated in your PR description.
