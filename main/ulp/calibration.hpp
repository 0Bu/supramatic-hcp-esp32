// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstdint>
namespace supramatic::ulp {
// Both counters are captured by one LP publication. HP scheduling and the time
// spent copying a report must not become part of the measured clock interval.
inline uint32_t calibrated_fast_hz(uint32_t before, uint32_t after, uint64_t first_tick,
                                   uint64_t last_tick, uint32_t slow_hz) {
    if (slow_hz < 100000 || slow_hz > 200000 || last_tick <= first_tick) return 0;
    const uint64_t elapsed = last_tick - first_tick;
    if (elapsed < slow_hz / 20U || elapsed > slow_hz / 2U) return 0;
    const uint64_t hz = static_cast<uint64_t>(after - before) * slow_hz / elapsed;
    return hz >= 12000000 && hz <= 24000000 ? static_cast<uint32_t>(hz) : 0;
}
} // namespace supramatic::ulp
