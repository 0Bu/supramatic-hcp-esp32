// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstdint>

namespace supramatic::hcp {
inline constexpr uint64_t pause_ack_timeout_us = 1'500'000;
// A receipt is admission evidence, not a documented drive-side pause lease.
struct PauseReport {
    bool     active{}, announced{}, confirmed{}, timed_out{}, transport_fault{};
    uint16_t named_address{};
    uint32_t generation{};
    uint32_t announcements{}, acknowledgements{}, rejected_acknowledgements{};
    uint64_t requested_us{}, announced_us{}, confirmed_us{};
};
} // namespace supramatic::hcp
