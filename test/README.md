# Tests

Use the `Makefile` facade (`make help`, `make test`, `make test-runtime SUITE=ota`,
`make test-sanitizers`, `make test-browser`) or the underlying wrappers in
[Build and tests](../docs/BUILD.md). Production logic
fixtures exercise protocol frames and timing policies. Runtime fixtures use
the actual owner and HTTP/HAP/Matter adapters against fake SDK boundaries.
The delivered UI and installer run in Node.js fixtures (`make test-ui`). The device UI also
runs in headless Chromium and WebKit via `scripts/test-home-browser.sh`.
The sanitizer wrapper checks ASan/UBSan and executes the runtime adapters.

The recorded [HCP scan](fixtures/hcp/README.md) compares every neutral reply
with a captured E4 B1 manual scan. Its deliberately changed reply must fail.
Timing at the drive and client behavior belong to separate hardware tests.
