// SPDX-License-Identifier: MIT
#pragma once
#include "mailbox.hpp"
#include "owner.hpp"
#include <cstring>
namespace supramatic::ulp {
// HP-only view. A retained responder is an opaque LP object, never an instance
// of the HP application's current C++ responder class. Offsets are signed.
struct ResidentLayout {
    uint16_t word[19];
};
struct ResidentReport {
    uint32_t       startup_bytes{};
    State          state{};
    GarageSnapshot garage{};
    hcp::Counters  counters{};
    uint32_t       frame_size{}, transfer_size{};
    uint64_t       transfer_us{};
    uint8_t        frame_header[8]{}, transfer[64]{};
};
// Keep successful copies sparse, but leave a busy frame's phase on the next HP
// worker tick. Repeated fixed 10-ms attempts can miss every stable publication.
inline uint64_t next_report_poll_us(uint64_t now, bool coherent) {
    return now + (coherent ? 10000 : 1000);
}
inline bool resident_layout_valid(const Contract& c, const ResidentLayout& l) {
    const auto*        w          = l.word;
    constexpr uint32_t tail_bytes = 88;
    return !std::memcmp(c.magic, "HCPULP1", 8) && c.schema == schema &&
           c.reserve == reserve_bytes && c.immutable_bytes && !(c.immutable_bytes % 4) &&
           c.immutable_bytes <= c.shared_offset && !(c.shared_offset % 8) &&
           c.shared_offset <= reserve_bytes - stack_bytes &&
           c.shared_bytes <= reserve_bytes - stack_bytes - c.shared_offset && w[0] == schema &&
           w[1] == c.shared_bytes && w[2] == sizeof(Control) && w[4] == 24 &&
           w[5] == c.report_offset && w[5] == w[4] + w[2] &&
           w[3] >= 8 + sizeof(State) + tail_bytes && w[1] == w[5] + w[3] &&
           w[6] == sizeof(GarageSnapshot) && w[7] == sizeof(hcp::Counters) &&
           w[8] == sizeof(State) && w[9] == sizeof(Intent) && w[10] == offsetof(Control, intents) &&
           w[11] == 8 + sizeof(State) && w[12] == w[3] - w[11] - tail_bytes &&
           w[13] == offsetof(State, rtc_ticks) && w[14] == offsetof(GarageSnapshot, last_bus_us) &&
           w[15] == offsetof(GarageSnapshot, last_state_us) && !(w[16] % 8) &&
           w[16] + w[6] <= w[12] && !(w[17] % 4) && w[17] >= w[16] + w[6] &&
           w[17] + w[7] <= w[12] && w[18] == offsetof(Control, trace_enabled);
}
// Word reads keep RTC traffic bounded. Publication changes at any point reject
// the whole sample; a cached observation keeps its original LP timestamp.
template <class Read>
bool read_resident_report(const Contract& c, const ResidentLayout& l, Read read,
                          ResidentReport& destination) {
    if (!resident_layout_valid(c, l)) return false;
    const auto* w    = l.word;
    const auto  base = c.shared_offset + c.report_offset;
    auto        copy = [&](uint32_t offset, void* to, size_t bytes) {
        auto* p = static_cast<uint8_t*>(to);
        for (size_t i = 0; i < bytes; i += 4) {
            const uint32_t value = read(base + offset + i);
            std::memcpy(p + i, &value, 4);
        }
    };
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        const uint32_t sequence = read(base);
        if (sequence & 1U) return false; // Revisit on a later tick, without spinning on RTC memory.
        __sync_synchronize();
        ResidentReport sample{};
        sample.startup_bytes = read(base + 4);
        copy(8, &sample.state, sizeof(sample.state));
        copy(w[11] + w[16], &sample.garage, sizeof(sample.garage));
        copy(w[11] + w[17], &sample.counters, sizeof(sample.counters));
        const uint32_t tail = w[3] - 88;
        copy(tail, &sample.frame_size, 4);
        copy(tail + 4, &sample.transfer_size, 4);
        copy(tail + 8, &sample.transfer_us, 8);
        copy(tail + 16, sample.frame_header, 8);
        copy(tail + 24, sample.transfer, 64);
        __sync_synchronize();
        if (sequence == read(base)) {
            destination = sample;
            return true;
        }
    }
    return false;
}
// Keep HP control lease and intent lifetimes slightly below the LP caps so cross-core
// RTC clock skew between LP frame stamping and HP publishing never drops valid intents.
inline constexpr uint64_t hp_lease_us              = 90000;
inline constexpr uint64_t hp_intent_skew_margin_us = 5000;
static_assert(hp_lease_us > 10000 && hp_lease_us < lease_us);
static_assert(hp_intent_skew_margin_us > 0 &&
              hp_intent_skew_margin_us < GarageCommands::lifetime_us);

inline uint64_t hp_lease_until_ticks(uint64_t now_ticks, uint32_t hz) noexcept {
    return now_ticks + us_to_ticks(hp_lease_us, hz);
}

inline uint64_t hp_intent_expires_ticks(uint64_t now_ticks, uint64_t remaining_us,
                                        uint64_t max_lifetime_us, uint32_t hz) noexcept {
    const uint64_t cap =
        max_lifetime_us > hp_intent_skew_margin_us ? max_lifetime_us - hp_intent_skew_margin_us : 1;
    const uint64_t bounded = remaining_us < cap ? remaining_us : cap;
    return now_ticks + us_to_ticks(bounded, hz);
}

// Physical factory reset and recovery reboots must confirm ULP intent retirement without
// deadlocking when the ULP already faulted (timing/pin/stack faults latch inhibited=1) or
// stopped reporting past its control lease. Live-bus OTA requires healthy drained(), while
// quiet disconnected OTA confirms inhibition once the fault-free resident passes lease_us.
inline bool reset_inhibit_confirmed(bool started, bool report_recent, bool control_inhibit,
                                    bool inhibit_published, uint64_t inhibit_published_us,
                                    uint64_t now_us, uint32_t control_epoch,
                                    uint32_t drain_sequence, State const& state) {
    if (!started || !control_inhibit || !inhibit_published) return false;
    if (report_recent)
        return state.inhibited && state.control_epoch == control_epoch &&
               static_cast<int32_t>(state.control_sequence - drain_sequence) >= 0;
    return now_us >= inhibit_published_us && now_us - inhibit_published_us > lease_us;
}
inline bool update_inhibit_confirmed(bool started, bool report_recent, bool healthy,
                                     bool control_inhibit, bool inhibit_published,
                                     uint64_t inhibit_published_us, uint64_t now_us,
                                     uint32_t control_epoch, uint32_t drain_sequence,
                                     uint32_t cookie, State const& state) {
    if (!started || !control_inhibit || !inhibit_published) return false;
    if (report_recent)
        return healthy && state.inhibited && state.control_epoch == control_epoch &&
               static_cast<int32_t>(state.control_sequence - drain_sequence) >= 0;
    return state.magic == magic && state.schema == schema && state.cookie == cookie &&
           state.entries == 1 && state.bit_cycles >= 200 && state.bit_cycles <= 500 &&
           !state.pin_faults && !state.stack_faults && !state.rx_timing_errors &&
           !state.tx_timing_errors && now_us >= inhibit_published_us &&
           now_us - inhibit_published_us > lease_us;
}
} // namespace supramatic::ulp
