// SPDX-License-Identifier: MIT
#pragma once
#include "owner.hpp"
#include <cstring>
namespace supramatic::ulp::migration {
enum Phase : uint32_t { Empty, Preparing, Keeper, Installed, Observing, Passed, Failed };
// HP-only record after the existing owner, flash and OTA records in RTC FAST.
// A new kernel lifetime is explicit; the old cookie/proof is never reused.
struct Receipt {
    uint32_t magic, nonce, phase, error, source_index, target_index;
    uint32_t source_cookie, target_cookie;
    uint8_t  source_sha[32], target_sha[32], authorizing_elf[32];
    uint32_t bit_cycles, tick_hz, source_gap_ticks, keeper_status, keeper_replies;
    uint32_t keeper_errors, maximum_gap_ticks, takeover_us, release_us, target_status;
    uint32_t owner_confirmed;
    uint32_t source_last_status_ticks, keeper_last_status_ticks, restored;
    uint8_t  requested_sha[32];
    uint32_t check;
};
static_assert(std::is_trivial<Receipt>::value);
inline uint32_t checksum(const Receipt& r) {
    const auto* p = reinterpret_cast<const uint8_t*>(&r);
    uint32_t    h = 2166136261U;
    for (size_t i = 0; i < offsetof(Receipt, check); ++i) h = (h ^ p[i]) * 16777619U;
    return h;
}
inline constexpr uint32_t journal_magic = 0x554d4731;
inline bool               has_trial_fields(const Receipt& r) {
    return r.nonce && r.source_cookie && r.target_cookie &&
           (r.source_cookie != r.target_cookie || (r.phase == Failed && r.restored == 1)) &&
           r.phase >= Preparing && r.phase <= Failed && r.source_index <= 1 &&
           r.target_index <= 1 && r.owner_confirmed <= 1 && r.restored <= 1;
}
inline bool valid(const Receipt& r) {
    return r.magic == journal_magic && has_trial_fields(r) && r.check == checksum(r);
}
inline bool installed(const Receipt& r, const Contract& c, uint32_t cookie) {
    return valid(r) && r.phase >= Installed && r.target_cookie == cookie &&
           !std::memcmp(r.target_sha, c.binary_sha, 32);
}
inline bool passed(const Receipt& r) {
    return valid(r) && r.phase == Passed && r.source_cookie != r.target_cookie && !r.error &&
           !r.restored && !r.keeper_errors && r.keeper_status >= 3 &&
           r.keeper_replies >= r.keeper_status && r.target_status >= 3 && r.bit_cycles >= 200 &&
           r.bit_cycles <= 500 && r.tick_hz >= 100000 && r.tick_hz <= 200000 &&
           r.source_gap_ticks && r.maximum_gap_ticks && r.maximum_gap_ticks <= r.source_gap_ticks &&
           r.takeover_us < 1000 && r.release_us < 1000;
}
inline bool recovered(const Receipt& r) {
    return valid(r) && r.phase == Failed && r.restored == 1 && r.owner_confirmed == 1 &&
           !std::memcmp(r.source_sha, r.target_sha, 32);
}
} // namespace supramatic::ulp::migration
