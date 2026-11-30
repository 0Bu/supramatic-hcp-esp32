// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Command words follow the pinned ESPHome HCP reference (GPL-3.0); see docs/REUSE.md.
// This owner-only controller never transmits spontaneously or retries a consumed pulse.
//
// Pacing follows the same reference, which learned the drive's behaviour the hard way:
//  - A direction change while the door travels can make the drive block or trip its obstruction
//    detection. Such a request is therefore executed as a Stop, never as a reversal at speed.
//  - 0x0140 is a toggle, not a dedicated stop: sent to a resting door it starts it again. A
//    second stop impulse within the reference's 500 ms lock is therefore withheld.
//  - No two action words are inserted closer together than the minimum pulse gap, and a
//    direction change after a stop waits for the drive to settle.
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
// Update/restart probes still require a fault-free drive. A fresh generic fault
// is diagnostic feedback, not a permanent lock on a NEW explicit drive command.
inline bool motion_feedback_valid(const GarageSnapshot& s, uint64_t now) {
    return command_feedback_valid(s, now) && !s.actuator_error;
}
// A stored timestamp is only compared when the clock did not move backwards.
inline bool within_since(uint64_t last_us, uint64_t now_us, uint64_t window_us) noexcept {
    return last_us != 0 && now_us >= last_us && now_us - last_us < window_us;
}
class GarageCommands {
public:
    static constexpr uint64_t lifetime_us       = 2'000'000;
    static constexpr uint64_t light_lifetime_us = 3'000'000;
    // Any two action words are at least this far apart.
    static constexpr uint64_t min_pulse_gap_us = 500'000;
    // The reference firmware's STOP_LOCK_MS: a second stop impulse this soon is withheld.
    static constexpr uint64_t stop_lock_us = 500'000;
    // A direction change this soon after a stop impulse waits for the drive to settle.
    static constexpr uint64_t reverse_settle_us = 1'000'000;

    uint32_t expired() const { return expired_; }

    // Clears the intent only; pulse/fault-stop timestamps retain their pacing barrier.
    void cancel() {
        cancel_motion();
        cancel_light();
    }
    // Retire the request without forgetting a direction already sent to the drive.
    void cancel_motion() { pending_ = DoorCommand::None; }
    // The sole feedback decoder calls this on a newly observed valid drive fault.
    // Repeating the same asserted status must not move this explicit-request barrier.
    void drive_fault(uint64_t now) {
        cancel_motion();
        starting_until_     = 0;
        stop_awaiting_rest_ = false; // A new explicit Stop may stop a drive-managed fault return.
        last_stop_us_       = now;
        fault_barrier_us_   = now;
    }
    void cancel_light() { pending_light_ = DoorCommand::None; }
    bool is_moving_or_starting(const GarageSnapshot& s, uint64_t now) const noexcept {
        return door_moving(s.state) || now < starting_until_;
    }
    // The start window exists only until the drive answers the pulse. Without this, a door that
    // reaches its end position inside the window turns a following opposite request into a Stop,
    // and that Stop is never emitted for a resting door: the request would be accepted and lost.
    void settle_start_window(const GarageSnapshot& s) noexcept {
        if (starting_until_ == 0) return;
        if (door_moving(s.state) || (started_ == DoorCommand::Open && s.state == DoorState::Open) ||
            (started_ == DoorCommand::Close && s.state == DoorState::Closed))
            starting_until_ = 0;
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
        if (command == DoorCommand::LightOn || command == DoorCommand::LightOff) {
            if (!observation_fresh(s.bus_seen, s.last_bus_us, now, bus_max_age_us) ||
                !observation_fresh(s.light_valid, s.last_light_us, now, bus_max_age_us) ||
                (expires && expires <= now))
                return false;
            const bool target_on = command == DoorCommand::LightOn;
            observe_light(s, now);
            if (toggle_active_) {
                // No automatic replay while feedback for a consumed toggle is outstanding.
                if (now < toggle_at_ + light_lifetime_us) return pending_light_ == command;
                cancel_light();
                toggle_active_ = false; // A NEW explicit request may re-arm after a failed timeout.
            }
            if (pending_light_ == command) return true; // Repeated taps cannot extend its deadline.
            if (s.light_on == target_on) {
                pending_light_ = DoorCommand::None;
                return true;
            }
            pending_light_ = command;
            light_expires_ = expires ? expires : now + light_lifetime_us;
            return true;
        }
        if (!command_feedback_valid(s, now) || (expires && expires <= now)) return false;
        // The IPC boundary whitelists all enum values before reaching this owner.
        const bool target =
            static_cast<uint8_t>(command) >= static_cast<uint8_t>(DoorCommand::OpenTarget);
        if (target) command = static_cast<DoorCommand>(static_cast<uint8_t>(command) - 5U);
        // An intent already waiting on the other core when the fault arrived
        // cannot become a recovery command. Only a later explicit request may.
        // The sole decoder/consumer uses one monotonic clock. Expiry was checked
        // above, so a queued deadline is after the boot/stop/fault barrier.
        // Without a supplied deadline this call itself is a new explicit request.
        const auto barrier = target ? fault_barrier_us_ : last_stop_us_;
        if (expires && expires - barrier <= lifetime_us) return false;
        if (command == DoorCommand::Close && s.obstruction_valid && s.obstruction_detected)
            return false;
        settle_start_window(s);
        observe_stop(s, now);
        const bool starting = now < starting_until_;
        if (command != DoorCommand::Stop) {
            if (!starting && ((command == DoorCommand::Open &&
                               (s.state == DoorState::Open || s.state == DoorState::Opening)) ||
                              (command == DoorCommand::Close &&
                               (s.state == DoorState::Closed || s.state == DoorState::Closing)))) {
                if (pending_ != DoorCommand::Stop) cancel_motion();
                return true;
            }
            if (door_moving(s.state) || (starting && command != started_))
                command = DoorCommand::Stop; // Never reverse at speed.
            else if (starting) {
                return command == started_; // Duplicate target during the start window.
            }
        }
        if (command == DoorCommand::Stop &&
            (stop_awaiting_rest_ || (!door_moving(s.state) && !starting))) {
            cancel_motion(); // A repeated toggle must never restart the same travel episode.
            return true;
        }
        pending_ = command;
        expires_ = expires ? expires : now + lifetime_us;
        return true;
    }

    CommandPayload take(const GarageSnapshot& s, uint64_t now) {
        // Broadcast commit and admission already observe start/stop transitions.
        // Poll consumption revalidates feedback but does not introduce new feedback.
        // 1. Motion command has highest priority
        if (pending_ != DoorCommand::None) {
            if (now >= expires_ || !command_feedback_valid(s, now)) {
                if (now >= expires_) ++expired_;
                cancel_motion();
                return {};
            }
            // Hold a due pulse, never drop it: the intent still expires on its own deadline.
            if (within_since(last_pulse_us_, now, min_pulse_gap_us)) return {};
            const bool moving = door_moving(s.state);
            if (pending_ == DoorCommand::Stop) {
                if (!moving && now < starting_until_) return {}; // Await the admitted start.
                if (!moving || stop_awaiting_rest_) {
                    cancel_motion();
                    return {}; // Never retain a stop that could start a later travel episode.
                }
                if (within_since(last_stop_us_, now, stop_lock_us)) return {};
                cancel_motion();
                return {emit(0x0140, now), 0};
            }
            if (moving) {
                // The door was started from elsewhere after the intent was queued.
                if ((pending_ == DoorCommand::Open && s.state == DoorState::Opening) ||
                    (pending_ == DoorCommand::Close && s.state == DoorState::Closing)) {
                    cancel_motion();
                    return {};
                }
                pending_ =
                    DoorCommand::Stop; // Stop first; a direction follows only from a new request.
                return {};
            }
            if ((pending_ == DoorCommand::Open && s.state == DoorState::Open) ||
                (pending_ == DoorCommand::Close && s.state == DoorState::Closed)) {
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
            return {emit(command == DoorCommand::Open ? 0x0110 : 0x0120, now), 0};
        }

        // 2. Light command (when no motion command is pending)
        if (pending_light_ != DoorCommand::None) {
            const bool target_on = pending_light_ == DoorCommand::LightOn;
            if (s.light_on == target_on) {
                pending_light_ = DoorCommand::None;
                return {};
            }
            if (now >= light_expires_ ||
                !observation_fresh(s.bus_seen, s.last_bus_us, now, bus_max_age_us) ||
                !observation_fresh(s.light_valid, s.last_light_us, now, bus_max_age_us)) {
                if (now >= light_expires_) ++expired_;
                pending_light_ = DoorCommand::None;
                return {};
            }
            if (toggle_active_) return {};
            // Defer only until the original deadline, including while the drive moves.
            if (is_moving_or_starting(s, now)) return {};
            // Hold a due pulse if an action word was just emitted
            if (within_since(last_pulse_us_, now, min_pulse_gap_us)) return {};
            last_pulse_us_ = now;
            toggle_active_ = true;
            toggle_from_   = s.light_on;
            toggle_at_     = now;
            // ESPHome 6c634e8: the single release half works on E4 B0/B1; absolute
            // gateway On/Off words were explicitly found incompatible with E4 B1.
            return {0x0800, 0x0200};
        }

        return {};
    }

private:
    void observe_light(const GarageSnapshot& s, uint64_t now) {
        if (toggle_active_ &&
            observation_fresh(s.light_valid, s.last_light_us, now, bus_max_age_us) &&
            s.last_light_us > toggle_at_ && s.light_on != toggle_from_) {
            toggle_active_ = false;
            // Complete the consumed toggle on its first actual receipt. A later
            // external change must never resurrect the original light intent.
            pending_light_ = DoorCommand::None;
        }
    }
    void observe_stop(const GarageSnapshot& s, uint64_t now) {
        if (!state_fresh(s, now, bus_max_age_us) || door_moving(s.state) ||
            s.state == DoorState::Unknown)
            return;
        if (s.last_state_us > last_stop_us_) stop_awaiting_rest_ = false;
        if (pending_ == DoorCommand::Stop && now >= starting_until_) cancel_motion();
    }
    uint32_t expired_{};
    uint16_t emit(uint16_t word, uint64_t now) noexcept {
        last_pulse_us_ = now;
        if (word == 0x0140) {
            last_stop_us_       = now;
            stop_awaiting_rest_ = true;
        }
        return word;
    }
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
