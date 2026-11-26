// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>
namespace supramatic::ulp {
inline constexpr uint32_t capture_frozen = 4U, rtu_started = 8U, capture_startup = 16U;
// A bootstrap prefix is not a Modbus ADU. Its suffix is opaque, not validated.
// Quarantine only before the first accepted binary request/broadcast. Never
// reopen this context on main-CPU restart, feedback expiry or a new BUS scan.
inline bool quarantine_startup(const uint8_t* p, size_t n, uint32_t flags) {
    if ((flags & rtu_started) || !p || n < 10 || n > 64 || p[0] != 2 || p[9] != 3) return false;
    // Match the envelope only. Its ASCII payload is opaque; the supported RTU
    // function codes are outside this alphabet.
    for (unsigned i = 1; i <= 8; ++i)
        if (!((p[i] >= '0' && p[i] <= '9') || (p[i] >= 'A' && p[i] <= 'F'))) return false;
    return n == 10 || p[10] == 10;
}
inline bool capture_needed(uint32_t flags, bool startup, bool trace) {
    if (startup) return trace && !(flags & capture_frozen);
    return !(flags & capture_frozen) || (flags & capture_startup);
}
} // namespace supramatic::ulp
