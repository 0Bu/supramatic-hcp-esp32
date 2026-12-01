# Pure logic (`main/logic/`)

Apply the repository policy in `../../AGENTS.md`.

- **Zero SDK dependencies**: Use standard C++17 headers only. Never include ESP-IDF, FreeRTOS, lwIP, NVS, mbedTLS, ESP-HAP, or ESP-Matter/CHIP headers in `main/logic/`.
- **ULP-safe boundaries**: Keep shared HCP/motion helpers trivially copyable and compatible with the ULP resident image constraints (`SUPRAMATIC_ULP_CORE` guards where applicable).
- **Deterministic and bounded**: Avoid unbounded dynamic allocation, blocking I/O, or hidden global mutable state. Use fixed buffers, explicit timestamps/generations, and fail-closed validation.
- **Host test coverage**: Every new header, state transition, parser, or safety decision in `main/logic/` must have deterministic unit tests (including hostile/boundary inputs) in `test/` wired into `scripts/run-mock-tests.sh` and `scripts/run-sanitizer-tests.sh`.
- **Firmware delegation**: Keep firmware units in `main/` delegating directly to the host-tested `main/logic/` primitives rather than duplicating rules.
