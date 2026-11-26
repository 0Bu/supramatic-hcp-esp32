// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstdint>
namespace supramatic::ota::retention {
// Byte-for-byte legacy records. Storage location is a transport-specific ABI.
struct BenchTicket {
    uint32_t magic;
    uint8_t  elf[32];
    uint32_t check;
};
struct AttemptReport {
    uint32_t magic, schema, stage, uptime_ms, issues, last_issues, interruptions;
    uint32_t healthy_ms, longest_healthy_ms, free_internal, largest_internal;
    uint32_t minimum_free, minimum_largest, owner_stack, hcp_stack;
    int32_t  sdk_error;
    uint8_t  elf[32];
    uint32_t check;
};
struct BusTicket {
    uint32_t magic;
    uint8_t  elf[32];
    uint32_t require_protocol;
    uint32_t check;
};
static_assert(sizeof(BenchTicket) == 40 && sizeof(AttemptReport) == 100 && sizeof(BusTicket) == 44);
} // namespace supramatic::ota::retention
