// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "garage_commands.hpp"

namespace supramatic {
// HP-only planner. The sole HCP worker owns this state; the retained LP remains
// responsible for fresh feedback, expiry and one-shot matching-poll insertion.
class DoorTarget {
public:
    static constexpr uint64_t debounce_us = 300'000;
    static constexpr uint64_t settle_us   = 1'000'000;
    enum class Kind { None, Send, Cancel, Settled };
    enum class Phase { Idle, Choose, StopQueued, WaitRest, Settle, DirectionQueued };
    enum class Reason {
        None,
        Inhibited,
        Ownership,
        Expired,
        Feedback,
        DriveFault,
        Sensor,
        External,
        Rejected
    };
    struct Action {
        Kind        kind{};
        DoorCommand command{};
        uint64_t    expires{};
    };

    void interrupt(uint32_t revision, uint64_t uncertain_until = 0) {
        pending_         = false;
        phase_           = Phase::Idle;
        revision_        = revision;
        uncertain_until_ = uncertain_until;
        reason_          = Reason::External;
    }
    void request(bool open, bool admission_fault, uint64_t now, uint64_t expires, uint32_t revision,
                 uint32_t epoch) {
        revision_            = revision;
        const bool new_fault = admission_fault && !fault_;
        if (pending_ && open == open_ && epoch == epoch_ && now < expires_ && !new_fault)
            return; // Identical writes extend neither deadline nor quiet time.
        if (!pending_ || epoch != epoch_ || now >= expires_ || new_fault) {
            phase_      = Phase::Choose;
            force_stop_ = now < uncertain_until_;
        } else if (phase_ == Phase::DirectionQueued) {
            phase_      = Phase::Choose;
            force_stop_ = true; // Retire the old unsent direction before replacing it.
        }
        pending_  = true;
        reason_   = Reason::None;
        open_     = open;
        expires_  = expires;
        ready_    = now + debounce_us;
        epoch_    = epoch;
        fault_    = admission_fault;
        last_now_ = now;
    }
    DoorControlStatus  status() const { return {pending_, open_, revision_, expires_}; }
    Phase              phase() const { return phase_; }
    Reason             reason() const { return reason_; }
    static const char* phase_name(unsigned phase) {
        constexpr const char* names[] = {"idle",      "choose", "stop_queued",
                                         "wait_rest", "settle", "direction_queued"};
        return phase < 6 ? names[phase] : "unknown";
    }
    static const char* reason_name(unsigned reason) {
        constexpr const char* names[] = {"none",    "inhibited", "ownership",
                                         "expired", "feedback",  "drive_fault",
                                         "sensor",  "external",  "rejected"};
        return reason < 9 ? names[reason] : "unknown";
    }
    void pulse(uint16_t word, uint64_t now) {
        if (word == 0x0110 || word == 0x0120) {
            start_word_ = word;
            start_at_   = now;
        } else if (word == 0x0140)
            start_word_ = 0;
        else
            return;
        if (!pending_) return;
        if (word == 0x0140 && phase_ == Phase::StopQueued) {
            stop_seen_ = now;
            phase_     = Phase::WaitRest;
        } else if (word == 0x0140 || phase_ == Phase::WaitRest || phase_ == Phase::Settle) {
            uncertain_until_ = now + GarageCommands::lifetime_us;
            (void)finish(Kind::Cancel, Reason::External); // Never retry an unexpected pulse.
        } else if (phase_ == Phase::StopQueued) {
            // An older direction can already be on the wire when Stop is queued.
            // Keep the one outstanding Stop; do not submit another toggle.
        } else if (phase_ != Phase::DirectionQueued || word != (open_ ? 0x0110 : 0x0120)) {
            force_stop_ = true;
            phase_      = Phase::Choose;
        }
    }
    Action poll(const GarageSnapshot& s, uint64_t now, uint32_t epoch, bool allowed) {
        const bool moving = door_moving(s.state);
        if (start_word_ && !within_since(start_at_, now, GarageCommands::lifetime_us))
            start_word_ = 0;
        if (start_word_ && state_fresh(s, now, bus_max_age_us) && s.last_state_us > start_at_ &&
            (moving || s.state == (start_word_ == 0x0110 ? DoorState::Open : DoorState::Closed)))
            start_word_ = 0;
        if (!pending_) return {};
        if (!allowed) return finish(Kind::Cancel, Reason::Inhibited);
        if (epoch != epoch_ || now < last_now_) return finish(Kind::Cancel, Reason::Ownership);
        if (now >= expires_) return finish(Kind::Cancel, Reason::Expired);
        if (!command_feedback_valid(s, now)) return finish(Kind::Cancel, Reason::Feedback);
        if (s.actuator_error && !fault_) return finish(Kind::Cancel, Reason::DriveFault);
        if (!open_ && s.obstruction_valid && s.obstruction_detected)
            return finish(Kind::Cancel, Reason::Sensor);
        last_now_           = now;
        fault_              = s.actuator_error;
        const bool matching = open_
                                  ? (s.state == DoorState::Open || s.state == DoorState::Opening)
                                  : (s.state == DoorState::Closed || s.state == DoorState::Closing);
        if (phase_ == Phase::Choose) {
            if (force_stop_ || (moving && !matching) ||
                (start_word_ && start_word_ != (open_ ? 0x0110 : 0x0120))) {
                stop_requested_ = now;
                stop_deadline_  = expires_;
                stop_moving_    = moving;
                phase_          = Phase::StopQueued;
                return {Kind::Send, DoorCommand::Stop, expires_};
            }
            if (matching) return finish(Kind::Settled);
            if (start_word_) return {}; // A direction is already in flight.
            // Cancelling/expiring a plan does not erase the physical rest timer.
            // A fresh explicit request must not shorten that same settling pause.
            if (!moving && rest_seen_ && now >= rest_seen_ && now - rest_seen_ < settle_us)
                return {};
            if (now < ready_) return {};
            return direction(now);
        }
        if (phase_ == Phase::StopQueued || phase_ == Phase::WaitRest) {
            if (now >= stop_deadline_) return finish(Kind::Cancel, Reason::Expired);
            const auto after = phase_ == Phase::WaitRest ? stop_seen_ : stop_requested_;
            stop_moving_ |= moving;
            if (!moving && !start_word_ && s.last_state_us > after) {
                // A verified endpoint may win the race with our Stop. A partial
                // stop without our pulse is an external interruption, not permission to restart.
                if (phase_ == Phase::StopQueued && stop_moving_ && s.state != DoorState::Open &&
                    s.state != DoorState::Closed)
                    return finish(Kind::Cancel, Reason::External);
                rest_seen_ = now;
                phase_     = Phase::Settle;
            }
            return {};
        }
        if (phase_ == Phase::Settle) {
            if (moving)
                return finish(Kind::Cancel,
                              Reason::External); // External movement supersedes the plan.
            if (now - rest_seen_ < settle_us || now < ready_) return {};
            if (matching) return finish(Kind::Settled);
            return direction(now);
        }
        if (phase_ == Phase::DirectionQueued && s.last_state_us > direction_requested_) {
            if (matching) return finish(Kind::Settled);
            if (moving)
                return finish(Kind::Cancel, Reason::External); // No retry after unexpected travel.
        }
        return {};
    }
    void rejected() { (void)finish(Kind::Cancel, Reason::Rejected); }

private:
    Action direction(uint64_t now) {
        phase_               = Phase::DirectionQueued;
        direction_requested_ = now;
        return {Kind::Send, open_ ? DoorCommand::OpenTarget : DoorCommand::CloseTarget, expires_};
    }
    Action finish(Kind kind, Reason reason = Reason::None) {
        pending_ = false;
        phase_   = Phase::Idle;
        reason_  = reason;
        return {kind};
    }
    bool     pending_{}, open_{}, fault_{}, force_stop_{}, stop_moving_{};
    uint32_t revision_{}, epoch_{};
    Phase    phase_{};
    uint16_t start_word_{};
    uint64_t start_at_{};
    Reason   reason_{};
    uint64_t expires_{}, ready_{}, last_now_{}, stop_requested_{}, stop_seen_{}, rest_seen_{},
        stop_deadline_{}, direction_requested_{}, uncertain_until_{};
};
} // namespace supramatic
