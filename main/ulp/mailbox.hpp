// SPDX-License-Identifier: MIT
#pragma once
#include "../logic/hcp_uap1.hpp"
#include <cstddef>
#include <cstdint>
#include <type_traits>
namespace supramatic::ulp {
inline constexpr uint32_t magic = 0x48435055, schema = 1;
inline constexpr uint32_t reserve_bytes = 8160, stack_bytes = 1024;
inline constexpr uint32_t rx_gpio = 5, tx_gpio = 6;
inline constexpr uint32_t slots = 3, lease_us = 100000;
struct Intent {
    uint32_t generation{}, command{};
    uint64_t expires_ticks{};
};
struct Control {
    uint32_t sequence{}, epoch{};
    uint64_t lease_until_ticks{};
    uint32_t inhibit{1}, cancel_all{}, cancel_light{};
    uint32_t trace_enabled{};  // Uses alignment padding; never affects command admission.
    Intent   intents[slots]{}; // motion, priority stop, lamp; one HP producer
};
// HP-only cancellation using the existing priority-slot retirement contract.
// A changed priority generation retires old motion before validating its pulse.
// None with no deadline can never be admitted as a Stop or any wire action.
inline void retire_motion(Control& control) {
    auto& priority = control.intents[1];
    if (++priority.generation == 0) ++priority.generation;
    priority.command       = 0;
    priority.expires_ticks = 0;
}
struct State {
    uint32_t magic{}, schema{}, cookie{}, entries{};
    uint64_t rtc_ticks{}, now_us{};
    uint32_t cycles{}, bit_cycles{}, rx_bytes{}, replies{};
    uint32_t max_status_gap_ticks{}, last_status_ticks{}, overflows{}, parity_errors{},
        framing_errors{};
    uint32_t rx_timing_errors{}, tx_timing_errors{}, rx_max_late{}, tx_max_late{};
    uint32_t pin_faults{}, stack_faults{}, runtime_flags{};
    uint32_t control_epoch{}, control_sequence{}, inhibited{1};
    uint32_t consumed[slots]{};
    uint32_t action_sequence{}, last_action{}, expired_intents{};
};
struct Report {
    uint32_t sequence{}, startup_bytes{};
    State    state{};
    // The responder itself lives in retained storage. The HP reader only copies
    // it and reads its observations; no duplicate LP snapshot buffers are needed.
    hcp::ContinuousResponder responder{};
    uint32_t                 frame_size{}, transfer_size{};
    uint64_t                 transfer_us{};
    uint8_t                  frame_header[8]{}, transfer[64]{};
};
struct Shared {
    uint32_t cookie{}, bit_cycles{}, gap_cycles{}, tick_hz{}, arm{}, tick_ratio{};
    Control  control{};
    Report   report{};
};
static_assert(std::is_trivially_copyable<Shared>::value);
static_assert(sizeof(Shared) % 4 == 0);
static_assert(offsetof(Shared, control) % 8 == 0, "Explicit padding must match both ABIs");
// Main-CPU helpers. The ULP uses a precomputed Q20 ratio, avoiding generic
// 64-bit division in RTC code. Relative error over a 3-second intent is <2 us,
// including integer rounding, for the admitted 100..200 kHz RTC clock range.
inline uint64_t ticks_to_us(uint64_t ticks, uint32_t hz) {
    return ticks / hz * 1000000ULL + ticks % hz * 1000000ULL / hz;
}
inline uint64_t us_to_ticks(uint64_t us, uint32_t hz) {
    return us / 1000000ULL * hz + (us % 1000000ULL * hz + 999999ULL) / 1000000ULL;
}
inline uint32_t tick_ratio(uint32_t hz) {
    return static_cast<uint32_t>(((1000000ULL << 20U) + hz / 2U) / hz);
}
inline __attribute__((noinline)) uint64_t fixed_ticks_to_us(uint64_t ticks, uint32_t ratio) {
    // Split before multiplication: the full 48-bit hardware tick count fits.
    return (ticks >> 20U) * ratio + ((ticks & 0xfffffU) * ratio >> 20U);
}
// Preserve age across main-CPU restarts. Older-than-boot or future samples are
// unavailable; copying a retained report must never give it a new timestamp.
inline uint64_t mapped_time(uint64_t value, uint64_t lp_now, uint64_t hp_now, bool& valid) {
    if (!valid || value > lp_now || lp_now - value > hp_now) {
        valid = false;
        return 0;
    }
    return hp_now - (lp_now - value);
}
// Admission is evaluated again by the ULP against its own current feedback.
template <class Core>
inline bool consume(Control const& control, State& report, Core& responder, uint64_t ticks,
                    uint64_t now, uint32_t hz, uint32_t ratio) {
    const bool changed = control.epoch != report.control_epoch;
    if (changed) {
        responder.cancel_commands();
        for (unsigned i = 0; i < slots; ++i) report.consumed[i] = control.intents[i].generation;
    }
    report.control_epoch    = control.epoch;
    report.control_sequence = control.sequence;
    const bool allowed =
        control.epoch && control.lease_until_ticks > ticks &&
        control.lease_until_ticks - ticks <= static_cast<uint32_t>((hz + 9U) / 10U) &&
        !control.inhibit;
    report.inhibited = !allowed;
    if (!allowed) {
        responder.cancel_commands();
        for (unsigned i = 0; i < slots; ++i) report.consumed[i] = control.intents[i].generation;
        return false;
    }
    // Cancellation generations are handled by the engine's persistent epoch state.
    auto admit = [&](unsigned i) {
        const auto& intent = control.intents[i];
        if (!intent.generation || intent.generation == report.consumed[i]) return;
        report.consumed[i]           = intent.generation; // exactly one attempt, even if rejected
        const bool     light         = i == 2;
        const uint32_t maximum_ticks = hz * (light ? 3U : 2U);
        // Motion whitelist: Open, Close, OpenTarget, CloseTarget. Range precedes
        // the shift; unknown 32-bit command values cannot invoke undefined shifts.
        if ((i == 0 && (intent.command >= 8 || (0xc6U & (1U << intent.command)) == 0)) ||
            (i == 1 && intent.command != 3) ||
            (light && (intent.command < 4 || intent.command > 5)) ||
            intent.expires_ticks <= ticks || intent.expires_ticks - ticks > maximum_ticks)
            return;
        // Over a two-second motion window the rounded Q20 rate can add less than
        // one microsecond. Remove that uncertainty before comparing the inferred
        // admission time to the last stop or fault. Every admitted tick lasts >= 5 us.
        const uint64_t expires =
            now + fixed_ticks_to_us(intent.expires_ticks - ticks, ratio) - (light ? 0U : 1U);
        (void)responder.submit(static_cast<DoorCommand>(intent.command), now, expires);
    };
    if (control.intents[1].generation != report.consumed[1]) {
        responder.cancel_motion();
        report.consumed[0] = control.intents[0].generation;
        admit(1);
    } else
        admit(0);
    admit(2);
    return true;
}
} // namespace supramatic::ulp
