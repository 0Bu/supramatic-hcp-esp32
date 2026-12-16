// SPDX-License-Identifier: MIT
#pragma once
#include "mailbox.hpp"
#include "owner.hpp"
#include <cstring>
namespace supramatic::ulp {
// Signed resident capability 3 accounts for Q20 rounding when reconstructing motion expiry.
inline constexpr uint32_t tick_ordered_motion = 3;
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

// The LP anchors both timestamps with the same Q20 clock. Their difference is
// rounded by less than one microsecond, well below half a tick at 100–200 kHz.
inline uint64_t hp_feedback_ticks(const State& state, const GarageSnapshot& sample, uint32_t hz) {
    if (!sample.raw_feedback_valid || !sample.actuator_error_valid ||
        sample.last_error_us != sample.last_broadcast_us || hz < 100'000 || hz > 200'000)
        return 0;
    const auto when  = sample.last_broadcast_us;
    const bool later = when >= state.now_us;
    const auto us    = later ? when - state.now_us : state.now_us - when;
    if (us > bus_max_age_us + bus_worker_max_age_us) return 0;
    const uint64_t ratio = tick_ratio(hz);
    const uint64_t ticks = ((us << 20) + ratio / 2) / ratio;
    if (!later && ticks > state.rtc_ticks) return 0;
    return later ? state.rtc_ticks + ticks : state.rtc_ticks - ticks;
}

// The LP infers motion admission time from the expiry. Shortening that expiry moves the
// command across a stop/fault barrier. Hold a new intent on the HP until its original
// deadline fits the LP window, with room for a frame timestamp taken before publication.
class HpControlPublisher {
public:
    struct ClockSample {
        uint64_t rtc_ticks, hp_us;
    };
    bool stage_motion(Control& control, DoorCommand command, uint64_t admission_ticks,
                      uint64_t window_us, uint64_t hp_expires, uint32_t hz,
                      ClockSample sampled = {}, uint32_t target_intents = 2) {
        if (command_ == DoorCommand::Stop && command != DoorCommand::Stop) return false;
        if (!admission_ticks || !window_us || hp_expires < window_us ||
            window_us > GarageCommands::lifetime_us)
            return false;
        // The slow RTC can drift relative to esp_timer after calibration. Preserve the
        // sampled origin in its own clock instead of reconstructing it when the owner runs.
        // Older residents have no sub-tick correction. Keep their conservative
        // upper bound even when it shortens the request by one complete RTC tick.
        uint64_t ticks = window_us * hz / 1'000'000;
        if (target_intents < tick_ordered_motion) {
            const uint64_t lp_ticks = (window_us << 20) / tick_ratio(hz);
            if (lp_ticks < ticks) ticks = lp_ticks;
        }
        if (!ticks) return false;
        // The LP may still hold the previous command even after acknowledging its slot.
        // Withdraw it before handing its deadline guard to a different motion.
        if (command == DoorCommand::Stop || published_.ticks) cancel_motion(control);
        command_ = command;
        // Original admissions have their own clock pair. A subsequent position step
        // uses the older drive frame for ordering and a real paired reading for expiry.
        if (!sampled.rtc_ticks) sampled = {admission_ticks, hp_expires - window_us};
        staged_ = {sampled.rtc_ticks, sampled.hp_us, admission_ticks + ticks, hp_expires};
        return true;
    }

    struct Publication {
        uint64_t wait_us;
        bool     lease_expired;
    };
    Publication publish(Control& control, uint64_t now_ticks, uint64_t hp_now, uint32_t hz,
                        uint32_t consumed_stop) {
        Publication result{0, control.lease_until_ticks && now_ticks >= control.lease_until_ticks};
        // The LP may have received no frames during the gap. Retire both unread slots and
        // commands already in its arbiter in the same control that restores its lease.
        if (result.lease_expired) cancel_all(control);
        control.lease_until_ticks = hp_lease_until_ticks(now_ticks, hz);
        // While the HP owns the bus it renews the lease frequently. A prior publication
        // must never gain another lease beyond its HP budget just because the RTC slowed.
        // Motion retirement leaves the ordinary control lease and the lamp slot intact.
        if (published_.ticks &&
            (hp_now >= published_.hp ||
             published_.guarded_end(now_ticks, hp_now, hz, control.lease_until_ticks) <
                 published_.ticks))
            cancel_motion(control);
        if (command_ == DoorCommand::None) return result;
        if (control.inhibit || now_ticks < staged_.origin_ticks || now_ticks >= staged_.ticks ||
            hp_now < staged_.origin_hp || hp_now >= staged_.hp) {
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
        // If even the next regular lease exceeds the remaining HP window, encode the
        // shorter bound before the first delivery. A near-barrier late request can
        // conservatively expire; an ordinary post-fault request keeps its exact RTC order.
        const uint64_t until =
            staged_.guarded_end(now_ticks, hp_now, hz, control.lease_until_ticks);
        if (until <= now_ticks) {
            discard_staged_motion();
            return result;
        }
        const uint64_t remaining = until - now_ticks;
        if (remaining > cap) {
            result.wait_us = ticks_to_us(remaining - cap, hz) + 1;
            return result;
        }
        write_hp_intent(control.intents[command_ == DoorCommand::Stop ? 1 : 0], command_, until);
        published_       = staged_;
        published_.ticks = until;
        discard_staged_motion();
        return result;
    }

    void discard_staged_motion() { command_ = DoorCommand::None; }
    void cancel_motion(Control& control) {
        discard_staged_motion();
        published_ = {};
        retire_motion(control);
    }
    void cancel_all(Control& control) {
        discard_staged_motion();
        published_ = {};
        ++control.cancel_all;
        for (auto& slot : control.intents) {
            slot.command       = 0;
            slot.expires_ticks = 0;
        }
    }

private:
    struct Deadline {
        uint64_t origin_ticks{}, origin_hp{}, ticks{}, hp{};

        uint64_t guarded_end(uint64_t rtc, uint64_t now, uint32_t hz, uint64_t lease) const {
            if (now < origin_hp || rtc < origin_ticks || now >= hp) return rtc;
            const uint64_t left   = hp - now;
            uint64_t       budget = left * hz / 1'000'000;
            const uint64_t age    = now - origin_hp;
            // A long wait gives us a second HP/RTC clock pair. If it shows a slow RTC,
            // use that measured rate for the remaining short budget. Allow one tick
            // for clock quantization when comparing the two readings.
            const uint64_t elapsed = rtc - origin_ticks;
            if (age >= hp_lease_us && elapsed + 1 < age * hz / 1'000'000)
                budget = left * (elapsed ? elapsed - 1 : 0) / age;
            const uint64_t limit = rtc + budget;
            return ticks > limit && lease > limit ? limit : ticks;
        }
    };
    DoorCommand command_{};
    Deadline    staged_{}, published_{};
};

// Broadcasts update snapshot timestamps in place without publishing a new
// s.rtc_ticks/s.now_us anchor, and cross-core RTC latching or Q20-to-integer
// tick conversion can place a just-received LP timestamp slightly ahead of
// the HP clock reading. Clamp only a tightly bounded future skew; larger
// future timestamps and older-than-boot timestamps remain invalid.
inline constexpr uint64_t hp_report_skew_margin_us   = 2000;
inline constexpr uint64_t hp_report_seqlock_grace_us = 500'000;
inline constexpr uint64_t hp_report_seqlock_stall_us = 50'000;
static_assert(hp_report_skew_margin_us > 0 && hp_report_skew_margin_us < bus_worker_max_age_us);
static_assert(hp_report_seqlock_grace_us > 0 &&
              hp_report_seqlock_grace_us <= bus_max_age_us - bus_worker_max_age_us);
static_assert(hp_report_seqlock_stall_us > 0 &&
              hp_report_seqlock_stall_us < hp_report_seqlock_grace_us);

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

// Track LP report recency without dropping on an active seqlock collision or broadcast-only
// intervals. Broadcasts update snapshot_.last_bus_us without stamping State::rtc_ticks/now_us,
// and an HP/flash pause can end mid-frame while shared.report.sequence is odd. Hold recent
// status past bus_worker_max_age_us only when !coherent AND sequence keeps advancing within
// hp_report_seqlock_stall_us, bounded overall by hp_report_seqlock_grace_us.
class HpReportFreshness {
public:
    void reset() noexcept { *this = {}; }

    bool update(uint64_t now_us, bool coherent, uint32_t observed_sequence, const State& s,
                const GarageSnapshot& garage, uint64_t stamp, uint32_t hz, uint32_t cookie,
                bool& stamp_ok_out, uint64_t& elapsed_ticks_out,
                uint64_t& report_age_us_out) noexcept {
        elapsed_ticks_out = 0;
        stamp_ok_out      = hp_rtc_elapsed_ticks(stamp, s.rtc_ticks, hz, elapsed_ticks_out);
        report_age_us_out = stamp_ok_out && hz ? ticks_to_us(elapsed_ticks_out, hz) : UINT64_MAX;
        const bool identity_ok = stamp_ok_out && hz && s.magic == magic && s.schema == schema &&
                                 s.cookie == cookie && s.entries == 1;
        uint64_t effective_age_us = report_age_us_out;
        if (identity_ok && garage.bus_seen && garage.last_bus_us > s.now_us) {
            const uint64_t lp_now = s.now_us + report_age_us_out;
            if (garage.last_bus_us <= lp_now + hp_report_skew_margin_us) {
                const uint64_t bus_age_us =
                    garage.last_bus_us >= lp_now ? 0 : lp_now - garage.last_bus_us;
                if (bus_age_us < effective_age_us) effective_age_us = bus_age_us;
            }
        }
        if (coherent) {
            last_coherent_sequence_  = observed_sequence;
            has_coherent_sequence_   = true;
            last_sequence_           = observed_sequence;
            last_sequence_change_us_ = now_us;
            has_sequence_            = true;
        } else if (!has_sequence_ || observed_sequence != last_sequence_) {
            last_sequence_           = observed_sequence;
            last_sequence_change_us_ = now_us;
            has_sequence_            = true;
        }
        bool recent = identity_ok && effective_age_us <= bus_worker_max_age_us;
        if (!recent && !coherent && was_recent_ && identity_ok && has_coherent_sequence_ &&
            observed_sequence != last_coherent_sequence_ && now_us >= last_sequence_change_us_ &&
            now_us - last_sequence_change_us_ <= hp_report_seqlock_stall_us &&
            effective_age_us <= bus_worker_max_age_us + hp_report_seqlock_grace_us) {
            recent = true;
        }
        was_recent_ = recent;
        return recent;
    }

private:
    uint32_t last_coherent_sequence_{}, last_sequence_{};
    uint64_t last_sequence_change_us_{};
    bool     has_coherent_sequence_{}, has_sequence_{}, was_recent_{};
};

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

// Recover hardware-observed transient wire states (for example 0x4260 while braking into the
// closed end-stop) when an already-deployed ULP resident still reports DoorState::Unknown.
// Only promotes snapshots whose current broadcast carried register 2 and failed solely on that
// state, keeping transport loss, short broadcasts, stale state, and unknown codes fail-closed.
inline void normalize_resident_state(GarageSnapshot& s) noexcept {
    if (!s.bus_seen || s.state_valid || !s.raw_feedback_valid || s.raw_register_count <= 2 ||
        s.raw_state != s.raw_registers[2])
        return;
    const DoorState decoded = decode_transient_door_state(s.raw_state);
    if (decoded == DoorState::Unknown) return;
    s.state         = decoded;
    s.state_valid   = true;
    s.last_state_us = s.last_broadcast_us;
    if (s.last_broadcast_us > s.last_feedback_us) s.last_feedback_us = s.last_broadcast_us;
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
