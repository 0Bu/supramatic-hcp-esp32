// SPDX-License-Identifier: AGPL-3.0-only
// Execute the actual server gate: retain handshake memory until commissioning completes.
#include <algorithm>
#include <cstdint>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
namespace {
bool        running{}, released{}, server{}, http_failed{}, start_failure{};
const char* phase = "disabled";
unsigned    starts{};
uint64_t    clock_ms{};
uint64_t    now_ms() { return clock_ms; }
std::string output;
bool        start_http_server() {
    ++starts;
    server = !start_failure;
    return server;
}
} // namespace
namespace matter_setup {
bool http_start_ready() {
    return !running || (released && std::strcmp(phase, "commissioning") != 0);
}
} // namespace matter_setup
namespace diagnostics {
void print(const char* format, ...) {
    char    line[128]{};
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    output += line;
}
} // namespace diagnostics
#include "setup_http.inc"
int main() {
    running = true;
    phase   = "commissioning";
    for (int i = 0; i < 100; ++i) assert(ensure_http_server());
    assert(starts == 0 && !server && output.empty());
    phase = "awaiting_homekit";
    for (int i = 0; i < 100; ++i) assert(ensure_http_server());
    assert(starts == 0 && !server && !http_failed); // Completion precedes BLE reclamation.
    released = true;
    assert(ensure_http_server() && server && starts == 1);
    assert(output == "SETUP_HTTP state=ready\n");
    assert(ensure_http_server() && starts == 1);
    server  = false;
    running = false;
    phase   = "disabled";
    assert(ensure_http_server() && starts == 2); // Native/retained setups start immediately.
    server = false;
    phase  = "portal";
    assert(ensure_http_server() && starts == 3);
    server        = false;
    start_failure = true;
    assert(ensure_http_server() && http_failed && starts == 4);
    start_failure = false;
    for (int i = 0; i < 100; ++i) assert(ensure_http_server());
    assert(starts == 4 && !server); // A failed start cannot become an allocation/retry loop.
    clock_ms = 1000;
    assert(ensure_http_server() && server && !http_failed && starts == 5);
    assert(output.find("state=failed") != std::string::npos);
    std::puts("Setup HTTP: commissioning reserves no HTTP task; native/resumed setup starts once; "
              "failed start uses bounded backoff and recovers without reboot");
}
