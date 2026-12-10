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
// The LP can stamp a frame before the HP publishes the control it reads for that frame.
inline constexpr uint64_t hp_lease_us              = 90000;
inline constexpr uint64_t hp_intent_skew_margin_us = 5000;
static_assert(hp_lease_us > 10000 && hp_lease_us < lease_us);
static_assert(hp_intent_skew_margin_us > 0 &&
              hp_intent_skew_margin_us < GarageCommands::lifetime_us);

inline uint64_t hp_lease_until_ticks(uint64_t now_ticks, uint32_t hz) noexcept {
    return now_ticks + us_to_ticks(hp_lease_us, hz);
}

inline uint64_t hp_light_expires_ticks(uint64_t now_ticks, uint64_t remaining_us,
                                       uint32_t hz) noexcept {
    constexpr auto cap     = GarageCommands::light_lifetime_us - hp_intent_skew_margin_us;
    const uint64_t bounded = remaining_us < cap ? remaining_us : cap;
    return now_ticks + us_to_ticks(bounded, hz);
}
inline void write_hp_intent(Intent& slot, DoorCommand command, uint64_t expires_ticks) {
    if (++slot.generation == 0) ++slot.generation;
    slot.command       = static_cast<uint32_t>(command);
    slot.expires_ticks = expires_ticks;
}

// The LP infers motion admission time from the expiry. Shortening that expiry moves the
// command across a stop/fault barrier. Hold a new intent on the HP until its original
// deadline fits the LP window, with room for a frame timestamp taken before publication.
class HpControlPublisher {
public:
    bool stage_motion(Control& control, DoorCommand command, uint64_t now_ticks,
                      uint64_t sampled_hp_us, uint64_t expires_us, uint32_t hz) {
        if (command_ == DoorCommand::Stop && command != DoorCommand::Stop) return false;
        if (expires_us <= sampled_hp_us) return false;
        const uint64_t remaining_us = expires_us - sampled_hp_us;
        if (remaining_us > GarageCommands::lifetime_us) return false;
        // Round down in both clocks. A tick rounded up by either conversion could make a
        // request at or before a fault appear newer than that fault to the LP.
        const uint64_t rtc_ticks = remaining_us * hz / 1'000'000;
        const uint64_t lp_ticks  = (remaining_us << 20) / tick_ratio(hz);
        const uint64_t ticks     = rtc_ticks < lp_ticks ? rtc_ticks : lp_ticks;
        if (!ticks) return false;
        command_       = command;
        expires_ticks_ = now_ticks + ticks;
        // Retire both unread directions and a direction already queued on the LP. This
        // cancellation has its own generation, distinct from the eventual Stop pulse.
        if (command == DoorCommand::Stop) retire_motion(control);
        return true;
    }

    struct Publication {
        uint64_t wait_us;
        bool     lease_expired;
    };
    Publication publish(Control& control, uint64_t now_ticks, uint32_t hz, uint32_t consumed_stop) {
        Publication result{0, control.lease_until_ticks && now_ticks >= control.lease_until_ticks};
        // The LP may have received no frames during the gap. Retire both unread slots and
        // commands already in its arbiter in the same control that restores its lease.
        if (result.lease_expired) cancel_all(control);
        control.lease_until_ticks = hp_lease_until_ticks(now_ticks, hz);
        if (command_ == DoorCommand::None) return result;
        if (control.inhibit || now_ticks >= expires_ticks_) {
            discard_staged_motion();
            return result;
        }
        // A changed priority generation consumes slot 0 even when it carries only a
        // cancellation. Keep a fresh direction private until the LP acknowledges that slot.
        const auto& priority = control.intents[1];
        if (command_ != DoorCommand::Stop && !priority.command &&
            priority.generation != consumed_stop)
            return result;
        constexpr auto safe_window_us = GarageCommands::lifetime_us - hp_intent_skew_margin_us;
        const uint64_t cap            = safe_window_us * hz / 1'000'000;
        const uint64_t remaining      = expires_ticks_ - now_ticks;
        if (remaining > cap) {
            result.wait_us = ticks_to_us(remaining - cap, hz) + 1;
            return result;
        }
        write_hp_intent(control.intents[command_ == DoorCommand::Stop ? 1 : 0], command_,
                        expires_ticks_);
        discard_staged_motion();
        return result;
    }

    void discard_staged_motion() { command_ = DoorCommand::None; }
    void cancel_all(Control& control) {
        discard_staged_motion();
        ++control.cancel_all;
        for (auto& slot : control.intents) {
            slot.command       = 0;
            slot.expires_ticks = 0;
        }
    }

private:
    DoorCommand command_{};
    uint64_t    expires_ticks_{};
};

// Broadcasts update snapshot timestamps in place without publishing a new
// s.rtc_ticks/s.now_us anchor, and cross-core RTC latching or Q20-to-integer
// tick conversion can place a just-received LP timestamp slightly ahead of
// the HP clock reading. Clamp only a tightly bounded future skew; larger
// future timestamps and older-than-boot timestamps remain invalid.
inline constexpr uint64_t hp_report_skew_margin_us = 2000;
static_assert(hp_report_skew_margin_us > 0 && hp_report_skew_margin_us < bus_worker_max_age_us);

inline bool hp_rtc_elapsed_ticks(uint64_t stamp, uint64_t anchor_ticks, uint32_t hz,
                                 uint64_t& elapsed_ticks) noexcept {
    if (stamp >= anchor_ticks) {
        elapsed_ticks = stamp - anchor_ticks;
        return true;
    }
    if (hz && anchor_ticks - stamp <= us_to_ticks(hp_report_skew_margin_us, hz)) {
        elapsed_ticks = 0;
        return true;
    }
    elapsed_ticks = 0;
    return false;
}

inline uint64_t hp_mapped_time(uint64_t value, uint64_t lp_now, uint64_t hp_now,
                               bool& valid) noexcept {
    if (!valid) return 0;
    if (value > lp_now) {
        if (value - lp_now <= hp_report_skew_margin_us) return hp_now;
        valid = false;
        return 0;
    }
    if (lp_now - value > hp_now) {
        valid = false;
        return 0;
    }
    return hp_now - (lp_now - value);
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
