// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "logic/diagnostic_log.hpp"
#include <cstdarg>
#include <cstdio>

struct httpd_req;
namespace supramatic {
struct GarageObservation;
}
namespace supramatic::mcp {
struct RpcId;
}
namespace supramatic::diagnostics {
void     initialize(); // called after HCP startup, before optional network services
int      send_report(httpd_req* request);
int      send_mcp_report(httpd_req* request, const mcp::RpcId& id);
void     sample_owner_stack();
uint32_t owner_stack_free();
void     log_hcp_resources(uint64_t now_ms, const GarageObservation& observation);
void     trace_memory(const char* stage);

// Record before console output, so a stalled USB consumer cannot hide the last project message.
// All call sites use fixed project formats and exclude station credentials and pairing material.
inline int print(const char* format, ...) __attribute__((format(printf, 1, 2)));
inline int print(const char* format, ...) {
    if (format == nullptr) return 0;
    char    line[768]{};
    va_list args, copy;
    va_start(args, format);
    va_copy(copy, args);
    const int count = std::vsnprintf(line, sizeof(line), format, copy);
    va_end(copy);
    if (count >= 0) ram_log.append(line, log_clock_ms ? log_clock_ms() : 0);
    const int written = std::vprintf(format, args);
    va_end(args);
    return written;
}
} // namespace supramatic::diagnostics
