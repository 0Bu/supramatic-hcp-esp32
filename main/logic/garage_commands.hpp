// SPDX-License-Identifier: MIT
#pragma once
// HCP2 drive-command arbiter and safety pacing.
// Converts bounded door and lamp intents into single-shot HCP2 register words
// (`0x0110` open, `0x0120` close, `0x0140` stop/impulse toggle, `0x0800/0x0200`
// lamp toggle) only when matching status polls are backed by fresh drive
// telemetry. Never transmits spontaneously, never retries a consumed pulse, and
// never reverses a travelling door without first stopping and settling.
#include "garage_state.hpp"

namespace supramatic {

enum class DoorCommand : uint8_t {
    None,
    Open,
    Close,
    Stop,
    LightOn,
    LightOff,
    OpenTarget,
    CloseTarget,
    Position
};

struct CommandPayload {
    uint16_t reg2{};
    uint16_t reg3{};
};

inline bool door_moving(DoorState s) {
    return s == DoorState::Opening || s == DoorState::Closing || s == DoorState::MovingToHalf ||
           s == DoorState::MovingToVent;
}

// Shared by admission and poll consumption; keep one copy in the small resident core.
__attribute__((noinline)) inline bool command_feedback_valid(const GarageSnapshot& s,
                                                             uint64_t              now) {
    return observation_fresh(s.bus_seen, s.last_bus_us, now, bus_max_age_us) &&
           state_fresh(s, now, bus_max_age_us) && s.state != DoorState::Unknown &&
           observation_fresh(s.actuator_error_valid, s.last_error_us, now, bus_max_age_us);
}

// Update/restart probes require a fault-free drive. A fresh generic fault is
// diagnostic feedback, not a permanent lock on a new explicit drive command.
inline bool motion_feedback_valid(const GarageSnapshot& s, uint64_t now) {
    return command_feedback_valid(s, now) && !s.actuator_error;
}

// Compare elapsed time only when the monotonic clock has not stepped backwards.
inline bool within_since(uint64_t last_us, uint64_t now_us, uint64_t window_us) noexcept {
    return last_us != 0 && now_us >= last_us && now_us - last_us < window_us;
}

class GarageCommands {
public:
    static constexpr uint64_t lifetime_us       = 2'000'000;
    static constexpr uint64_t light_lifetime_us = 3'000'000;
    // Minimum spacing between any two emitted HCP2 action pulses.
    static constexpr uint64_t min_pulse_gap_us = 500'000;
    // Cooldown after a stop toggle (0x0140) so a second pulse cannot restart a resting door.
    static constexpr uint64_t stop_lock_us = 500'000;
    // Settle interval after a stop impulse before emitting a new direction pulse.
    static constexpr uint64_t reverse_settle_us = 1'000'000;

    uint32_t expired() const { return expired_; }

    // Clears pending intents while keeping pulse/stop/fault pacing barriers intact.
    void cancel() {
        cancel_motion();
        cancel_light();
    }

    // Retire the pending motion intent without clearing start-window tracking.
    void cancel_motion() { pending_ = DoorCommand::None; }

    // Called by the sole broadcast decoder when a new drive fault transition arrives.
    // Repeated broadcasts with the same fault bit must not advance this barrier.
    void drive_fault(uint64_t now) {
        cancel_motion();
        starting_until_     = 0;
        stop_awaiting_rest_ = false; // Allow an explicit Stop during a drive-managed fault return.
        last_stop_us_       = now;
        fault_barrier_us_   = now;
    }

    void cancel_light() { pending_light_ = DoorCommand::None; }

    bool is_moving_or_starting(const GarageSnapshot& s, uint64_t now) const noexcept {
        return door_moving(s.state) || now < starting_until_;
    }

    // End the start guard as soon as the drive reports motion or reaches the target end stop,
    // so an immediate opposite request is not misclassified as an unacknowledged start.
    void settle_start_window(const GarageSnapshot& s) noexcept {
        if (starting_until_ == 0) return;
        if (door_moving(s.state) || (started_ == DoorCommand::Open && s.state == DoorState::Open) ||
            (started_ == DoorCommand::Close && s.state == DoorState::Closed)) {
            starting_until_ = 0;
        }
    }

    void observe(const GarageSnapshot& s, uint64_t now) {
        settle_start_window(s);
        observe_stop(s, now);
        observe_light(s, now);
    }

    bool submit(DoorCommand command, const GarageSnapshot& s, uint64_t now, uint64_t expires = 0) {
#ifdef SUPRAMATIC_ULP_CORE
        // The ULP mailbox whitelist already rejects DoorCommand::Position (>= 8); keep the
        // resident ULP kernel binary unchanged so ordinary LAN OTA needs no kernel handoff.
        if (command == DoorCommand::None) return false;
#else
        if (command == DoorCommand::None || command == DoorCommand::Position) return false;
#endif
        if (is_light_command(command)) return submit_light(command, s, now, expires);
        return submit_motion(command, s, now, expires);
    }

    CommandPayload take(const GarageSnapshot& s, uint64_t now) {
        if (pending_ != DoorCommand::None) return take_motion(s, now);
        if (pending_light_ != DoorCommand::None) return take_light(s, now);
        return {};
    }

private:
    static constexpr uint16_t action_open          = 0x0110;
    static constexpr uint16_t action_close         = 0x0120;
    static constexpr uint16_t action_stop          = 0x0140;
    static constexpr uint16_t action_light_toggle  = 0x0800;
    static constexpr uint16_t action_light_release = 0x0200;

    static constexpr bool is_light_command(DoorCommand command) noexcept {
        return command == DoorCommand::LightOn || command == DoorCommand::LightOff;
    }

    static bool has_fresh_light_feedback(const GarageSnapshot& s, uint64_t now) noexcept {
        return observation_fresh(s.bus_seen, s.last_bus_us, now, bus_max_age_us) &&
               observation_fresh(s.light_valid, s.last_light_us, now, bus_max_age_us);
    }

    static bool already_at_or_moving_toward(DoorCommand command, const GarageSnapshot& s) noexcept {
        return (command == DoorCommand::Open &&
                (s.state == DoorState::Open || s.state == DoorState::Opening)) ||
               (command == DoorCommand::Close &&
                (s.state == DoorState::Closed || s.state == DoorState::Closing));
    }

    static bool already_at_endpoint(DoorCommand command, const GarageSnapshot& s) noexcept {
        return (command == DoorCommand::Open && s.state == DoorState::Open) ||
               (command == DoorCommand::Close && s.state == DoorState::Closed);
    }

    bool submit_light(DoorCommand command, const GarageSnapshot& s, uint64_t now,
                      uint64_t expires) {
        if (!has_fresh_light_feedback(s, now) || (expires && expires <= now)) return false;
        const bool target_on = command == DoorCommand::LightOn;
        observe_light(s, now);
        if (toggle_active_) {
            // Suppress automatic replay while waiting for feedback from an emitted toggle.
            if (now < toggle_at_ + light_lifetime_us) return pending_light_ == command;
            cancel_light();
            toggle_active_ = false; // Allow a new explicit request after timeout.
        }
        if (pending_light_ == command) return true; // Repeated taps cannot extend the deadline.
        if (s.light_on == target_on) {
            pending_light_ = DoorCommand::None;
            return true;
        }
        pending_light_ = command;
        light_expires_ = expires ? expires : now + light_lifetime_us;
        return true;
    }

    bool submit_motion(DoorCommand command, const GarageSnapshot& s, uint64_t now,
                       uint64_t expires) {
        if (!command_feedback_valid(s, now) || (expires && expires <= now)) return false;
        // The IPC boundary whitelists all enum values before reaching this owner.
        const bool target =
            static_cast<uint8_t>(command) >= static_cast<uint8_t>(DoorCommand::OpenTarget);
        if (target) command = static_cast<DoorCommand>(static_cast<uint8_t>(command) - 5U);
        // Intents queued before a stop or fault barrier cannot run afterwards; only a fresh
        // request stamped after the barrier may proceed.
        const auto barrier = target ? fault_barrier_us_ : last_stop_us_;
        if (expires && expires - barrier <= lifetime_us) return false;
        if (command == DoorCommand::Close && s.obstruction_valid && s.obstruction_detected)
            return false;
        settle_start_window(s);
        observe_stop(s, now);
        const bool starting = now < starting_until_;
        if (command != DoorCommand::Stop) {
            if (!starting && already_at_or_moving_toward(command, s)) {
                if (pending_ != DoorCommand::Stop) cancel_motion();
                return true;
            }
            if (door_moving(s.state) || (starting && command != started_)) {
                command = DoorCommand::Stop; // Stop first; never reverse mid-travel.
            } else if (starting) {
                return command == started_; // Duplicate target during the start window.
            }
        }
        if (command == DoorCommand::Stop &&
            (stop_awaiting_rest_ || (!door_moving(s.state) && !starting))) {
            cancel_motion(); // Never send 0x0140 to a resting or already-stopped door.
            return true;
        }
        pending_ = command;
        expires_ = expires ? expires : now + lifetime_us;
        return true;
    }

    CommandPayload take_motion(const GarageSnapshot& s, uint64_t now) {
        if (now >= expires_ || !command_feedback_valid(s, now)) {
            if (now >= expires_) ++expired_;
            cancel_motion();
            return {};
        }
        if (within_since(last_pulse_us_, now, min_pulse_gap_us)) return {};
        const bool moving = door_moving(s.state);
        if (pending_ == DoorCommand::Stop) {
            if (!moving && now < starting_until_) return {}; // Wait for the start pulse feedback.
            if (!moving || stop_awaiting_rest_) {
                cancel_motion();
                return {};
            }
            if (within_since(last_stop_us_, now, stop_lock_us)) return {};
            cancel_motion();
            return {emit_action(action_stop, now), 0};
        }
        if (moving) {
            // The door started moving externally after the intent was queued.
            if (already_at_or_moving_toward(pending_, s)) {
                cancel_motion();
                return {};
            }
            if (stop_awaiting_rest_) {
                cancel_motion();
                return {};
            }
            pending_ = DoorCommand::Stop;
            if (within_since(last_stop_us_, now, stop_lock_us)) return {};
            cancel_motion();
            return {emit_action(action_stop, now), 0};
        }
        if (already_at_endpoint(pending_, s)) {
            cancel_motion();
            return {};
        }
        if (pending_ == DoorCommand::Close && s.obstruction_valid && s.obstruction_detected) {
            cancel_motion();
            return {};
        }
        if (within_since(last_stop_us_, now, reverse_settle_us)) return {};
        const auto command = pending_;
        cancel_motion();
        started_        = command;
        starting_until_ = now + lifetime_us;
        return {emit_action(command == DoorCommand::Open ? action_open : action_close, now), 0};
    }

    CommandPayload take_light(const GarageSnapshot& s, uint64_t now) {
        const bool target_on = pending_light_ == DoorCommand::LightOn;
        if (s.light_on == target_on) {
            pending_light_ = DoorCommand::None;
            return {};
        }
        if (now >= light_expires_ || !has_fresh_light_feedback(s, now)) {
            if (now >= light_expires_) ++expired_;
            pending_light_ = DoorCommand::None;
            return {};
        }
        if (toggle_active_) return {};
        // Defer lamp toggles while the door is starting or travelling until the original deadline.
        if (is_moving_or_starting(s, now)) return {};
        if (within_since(last_pulse_us_, now, min_pulse_gap_us)) return {};
        last_pulse_us_ = now;
        toggle_active_ = true;
        toggle_from_   = s.light_on;
        toggle_at_     = now;
        // SupraMatic E4 B0/B1 requires the {0x0800, 0x0200} pulse/release toggle pair.
        return {action_light_toggle, action_light_release};
    }

    void observe_light(const GarageSnapshot& s, uint64_t now) {
        if (toggle_active_ &&
            observation_fresh(s.light_valid, s.last_light_us, now, bus_max_age_us) &&
            s.last_light_us > toggle_at_ && s.light_on != toggle_from_) {
            toggle_active_ = false;
            // Retire the consumed toggle on the first observed transition so later local changes
            // cannot re-trigger it.
            pending_light_ = DoorCommand::None;
        }
    }

    void observe_stop(const GarageSnapshot& s, uint64_t now) {
        if (!state_fresh(s, now, bus_max_age_us) || door_moving(s.state) ||
            s.state == DoorState::Unknown) {
            return;
        }
        if (s.last_state_us > last_stop_us_) stop_awaiting_rest_ = false;
        if (pending_ == DoorCommand::Stop && now >= starting_until_) cancel_motion();
    }

    uint16_t emit_action(uint16_t word, uint64_t now) noexcept {
        last_pulse_us_ = now;
        if (word == action_stop) {
            last_stop_us_       = now;
            stop_awaiting_rest_ = true;
        }
        return word;
    }

    uint32_t    expired_{};
    DoorCommand pending_ = DoorCommand::None;
    bool        stop_awaiting_rest_{};
    DoorCommand started_       = DoorCommand::None;
    DoorCommand pending_light_ = DoorCommand::None;
    bool        toggle_active_{}, toggle_from_{};
    uint64_t    toggle_at_{};
    uint64_t    fault_barrier_us_{};
    uint64_t    expires_{}, starting_until_{}, last_pulse_us_{}, last_stop_us_{}, light_expires_{};
};

} // namespace supramatic
