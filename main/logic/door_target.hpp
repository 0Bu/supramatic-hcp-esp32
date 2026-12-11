// SPDX-License-Identifier: MIT
#pragma once
#include "garage_commands.hpp"

namespace supramatic {
// HP-only planner. The sole HCP worker owns this state; the retained LP remains
// responsible for fresh feedback, expiry and one-shot matching-poll insertion.
class DoorTarget {
public:
    static constexpr uint64_t debounce_us       = 300'000;
    static constexpr uint64_t settle_us         = 1'000'000;
    static constexpr uint8_t  endpoint_snap_200 = 6; // 3 %
    static constexpr uint8_t  deadband_200      = 6; // 3 %
    static constexpr uint8_t  default_lead_200  = 3; // 1.5 %
    static constexpr uint8_t  min_lead_200      = 2; // 1 %
    static constexpr uint8_t  max_lead_200      = 5; // 2.5 %
    static constexpr uint64_t lead_time_us      = 250'000;
    static_assert(min_lead_200 <= default_lead_200 && default_lead_200 <= max_lead_200 &&
                      max_lead_200 <= deadband_200,
                  "Stop lead must stay within deadband_200 so a zero-coast stop still settles");
    static constexpr uint64_t position_travel_timeout_us = 45'000'000;
    enum class Kind { None, Send, Cancel, Settled };
    enum class Phase {
        Idle,
        Choose,
        StopQueued,
        WaitRest,
        Settle,
        DirectionQueued,
        TrackPosition,
        StopAtTarget
    };
    enum class Reason {
        None,
        Inhibited,
        Ownership,
        Expired,
        Feedback,
        DriveFault,
        Sensor,
        External,
        Rejected,
        TargetMissed
    };
    struct Action {
        Kind        kind{};
        DoorCommand command{};
        uint64_t    expires{};
        uint64_t    admission_ticks{}; // Original user window; later position steps have their own.
    };

    void interrupt(uint32_t revision, uint64_t uncertain_until = 0) {
        pending_         = false;
        has_position_    = false;
        stop_moving_     = false;
        target_200_      = 0;
        vel_200_per_s_   = 0;
        phase_           = Phase::Idle;
        revision_        = revision;
        uncertain_until_ = uncertain_until;
        reason_          = Reason::External;
    }
    void request(bool open, bool admission_fault, uint64_t now, uint64_t expires, uint32_t revision,
                 uint32_t epoch, uint64_t admission_ticks = 0) {
        revision_            = revision;
        const bool new_fault = admission_fault && !fault_;
        if (pending_ && !has_position_ && open == open_ && epoch == epoch_ &&
            now < status().expires_us && !new_fault)
            return; // Identical writes extend neither deadline nor quiet time.
        if (!pending_ || epoch != epoch_ || now >= status().expires_us || new_fault) {
            phase_      = Phase::Choose;
            force_stop_ = now < uncertain_until_;
        } else if (phase_ == Phase::DirectionQueued) {
            phase_      = Phase::Choose;
            force_stop_ = true; // Retire the old unsent direction before replacing it.
        } else if (phase_ == Phase::StopAtTarget) {
            phase_ = stop_seen_ ? Phase::WaitRest : Phase::StopQueued;
        } else if (phase_ == Phase::TrackPosition) {
            phase_      = Phase::Choose;
            force_stop_ = false;
        }
        pending_         = true;
        has_position_    = false;
        target_200_      = open ? 200 : 0;
        reason_          = Reason::None;
        open_            = open;
        admission_ticks_ = admission_ticks;
        expires_         = expires;
        ready_           = now + debounce_us;
        epoch_           = epoch;
        fault_           = admission_fault;
        last_now_        = now;
    }
    // The LP's latest snapshot can span several broadcasts. Track possible rising fault
    // edges even while a ticket is in the HP queue. The original RTC deadline protects
    // endpoint commands. A position plan later starts new pulse windows of its own.
    void observe_fault(const GarageSnapshot& s, uint32_t broadcasts, uint64_t raw_broadcast_us) {
        if (!s.raw_feedback_valid && !s.actuator_error_valid)
            fault_may_be_clear_ = true; // Transport loss re-arms the decoder's fault edge.
        if (broadcasts == last_broadcasts_ && raw_broadcast_us == last_broadcast_us_) return;

        // A saturated counter and a new raw timestamp cannot distinguish one frame from
        // many. Count regressions also break continuity. Three frames suffice to hide a
        // clear/set/clear cycle even when the previous known fault was set.
        const uint32_t frames = broadcasts > last_broadcasts_ && broadcasts != UINT32_MAX
                                    ? broadcasts - last_broadcasts_
                                    : 3;
        last_broadcasts_      = broadcasts;
        last_broadcast_us_    = raw_broadcast_us;

        // A known short broadcast cannot change the fault bit. Each unobserved full
        // broadcast can change it once. From a known set bit, one intervening report
        // followed by a confirmed clear still proves no new rising edge occurred.
        const bool partial =
            s.raw_feedback_valid && s.raw_register_count > 0 && s.raw_register_count <= 6;
        const uint32_t unseen       = frames - 1 + (!s.actuator_error_valid && !partial);
        const bool     may_be_clear = fault_may_be_clear_ || unseen != 0;
        if (unseen >= 2 || (unseen && fault_may_be_clear_) ||
            (s.actuator_error_valid && s.actuator_error && may_be_clear))
            ++fault_sequence_;
        fault_may_be_clear_ = s.actuator_error_valid ? !s.actuator_error : may_be_clear;
    }
    uint32_t fault_sequence() const { return fault_sequence_; }

    void request_position(uint8_t target_200, bool admission_fault, uint64_t now, uint64_t expires,
                          uint32_t revision, uint32_t epoch, uint64_t admission_ticks = 0,
                          uint32_t admission_fault_sequence = 0) {
        if (target_200 > 200) target_200 = 200;
        if (target_200 <= endpoint_snap_200) {
            request(false, admission_fault, now, expires, revision, epoch, admission_ticks);
            return;
        }
        if (target_200 >= 200 - endpoint_snap_200) {
            request(true, admission_fault, now, expires, revision, epoch, admission_ticks);
            return;
        }
        revision_            = revision;
        const bool new_fault = (admission_fault && !fault_) ||
                               (has_position_ && admission_fault_sequence != plan_fault_sequence_);
        if (pending_ && has_position_ && target_200 == target_200_ && epoch == epoch_ &&
            now < status().expires_us && !new_fault)
            return;
        if (!pending_ || epoch != epoch_ || now >= status().expires_us || new_fault) {
            phase_      = Phase::Choose;
            force_stop_ = now < uncertain_until_;
        } else if (phase_ == Phase::DirectionQueued) {
            phase_      = Phase::Choose;
            force_stop_ = true;
        } else if (phase_ == Phase::StopAtTarget) {
            phase_ = stop_seen_ ? Phase::WaitRest : Phase::StopQueued;
        } else if (phase_ == Phase::TrackPosition) {
            const bool same_ahead =
                pos_sample_valid_ && ((open_ && target_200 > last_pos_sample_) ||
                                      (!open_ && target_200 < last_pos_sample_));
            if (!same_ahead) {
                phase_      = Phase::Choose;
                force_stop_ = false;
            }
        }
        pending_         = true;
        has_position_    = true;
        target_200_      = target_200;
        travel_deadline_ = now + position_travel_timeout_us;
        reason_          = Reason::None;
        if (phase_ == Phase::Choose && pos_sample_valid_) open_ = target_200 > last_pos_sample_;
        plan_fault_sequence_ = admission_fault_sequence;
        admission_ticks_     = admission_ticks;
        expires_             = expires;
        direction_deadline_  = expires;
        ready_               = now + debounce_us;
        epoch_               = epoch;
        fault_               = admission_fault;
        last_now_            = now;
    }
    DoorControlStatus status() const {
        return {pending_, open_, revision_, phase_deadline(), has_position_, target_200_};
    }
    uint64_t           admission_ticks() const { return admission_ticks_; }
    Phase              phase() const { return phase_; }
    Reason             reason() const { return reason_; }
    static const char* phase_name(unsigned phase) {
        constexpr const char* names[] = {"idle",           "choose",        "stop_queued",
                                         "wait_rest",      "settle",        "direction_queued",
                                         "track_position", "stop_at_target"};
        return phase < 8 ? names[phase] : "unknown";
    }
    static const char* reason_name(unsigned reason) {
        constexpr const char* names[] = {"none",     "inhibited",    "ownership", "expired",
                                         "feedback", "drive_fault",  "sensor",    "external",
                                         "rejected", "target_missed"};
        return reason < 10 ? names[reason] : "unknown";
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
        if (word == 0x0140 && (phase_ == Phase::StopQueued || phase_ == Phase::StopAtTarget)) {
            stop_seen_ = now;
            if (phase_ == Phase::StopQueued) phase_ = Phase::WaitRest;
        } else if (word == 0x0140 || phase_ == Phase::WaitRest || phase_ == Phase::Settle ||
                   phase_ == Phase::TrackPosition || phase_ == Phase::StopAtTarget) {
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
        if (state_fresh(s, now, bus_max_age_us) && s.state != DoorState::Unknown) {
            if (moving) {
                observed_moving_ = true;
            } else if (observed_moving_) {
                observed_moving_ = false;
                rest_seen_       = now;
            }
        }
        update_velocity(s, moving);
        if (!pending_) return {};
        if (!allowed) return finish(Kind::Cancel, Reason::Inhibited);
        if (epoch != epoch_ || now < last_now_) return finish(Kind::Cancel, Reason::Ownership);
        const uint64_t active_deadline = phase_deadline();
        if (now >= active_deadline) return finish(Kind::Cancel, Reason::Expired);
        if (!command_feedback_valid(s, now)) return finish(Kind::Cancel, Reason::Feedback);
        if (has_position_ && !position_fresh(s, now, bus_max_age_us))
            return finish(Kind::Cancel, Reason::Feedback);
        if (s.actuator_error && !fault_) return finish(Kind::Cancel, Reason::DriveFault);
        if (has_position_ && plan_fault_sequence_ != fault_sequence_)
            return finish(Kind::Cancel, Reason::Feedback);
        if (!has_position_ && !open_ && s.obstruction_valid && s.obstruction_detected)
            return finish(Kind::Cancel, Reason::Sensor);
        last_now_ = now;
        fault_    = s.actuator_error;
        if (has_position_) return poll_position(s, now, moving);
        const bool matching = open_
                                  ? (s.state == DoorState::Open || s.state == DoorState::Opening)
                                  : (s.state == DoorState::Closed || s.state == DoorState::Closing);
        if (phase_ == Phase::Choose) {
            if (force_stop_ || (moving && !matching) ||
                (start_word_ && start_word_ != (open_ ? 0x0110 : 0x0120))) {
                stop_requested_ = now;
                stop_seen_      = 0;
                stop_deadline_  = expires_;
                stop_moving_    = moving;
                phase_          = Phase::StopQueued;
                return {Kind::Send, DoorCommand::Stop, expires_, admission_ticks_};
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
            if (matching) {
                if (!moving) rest_seen_ = now;
                return finish(Kind::Settled);
            }
            if (moving)
                return finish(Kind::Cancel, Reason::External); // No retry after unexpected travel.
        }
        return {};
    }
    void rejected() { (void)finish(Kind::Cancel, Reason::Rejected); }

private:
    static uint8_t abs_diff(uint8_t a, uint8_t b) noexcept {
        return a >= b ? static_cast<uint8_t>(a - b) : static_cast<uint8_t>(b - a);
    }
    uint64_t phase_deadline() const noexcept {
        if (phase_ == Phase::StopQueued || phase_ == Phase::WaitRest ||
            phase_ == Phase::StopAtTarget)
            return stop_deadline_;
        if (!has_position_) return expires_;
        if (phase_ == Phase::TrackPosition) return travel_deadline_;
        if (phase_ == Phase::Settle || phase_ == Phase::DirectionQueued) return direction_deadline_;
        return expires_;
    }
    void update_velocity(const GarageSnapshot& s, bool moving) noexcept {
        if (!s.position_valid) return;
        if (!moving) vel_200_per_s_ = 0;
        if (!pos_sample_valid_) {
            pos_sample_valid_   = true;
            last_pos_sample_    = s.position_200;
            last_pos_sample_us_ = s.last_position_us;
            return;
        }
        if (s.last_position_us > last_pos_sample_us_) {
            if (!moving) {
                last_pos_sample_    = s.position_200;
                last_pos_sample_us_ = s.last_position_us;
            } else if (s.position_200 != last_pos_sample_) {
                const uint64_t dt_us = s.last_position_us - last_pos_sample_us_;
                const uint32_t dp    = abs_diff(s.position_200, last_pos_sample_);
                if (dt_us >= 50'000 && dt_us <= 2'000'000) {
                    uint32_t inst =
                        static_cast<uint32_t>((static_cast<uint64_t>(dp) * 1'000'000ULL) / dt_us);
                    if (inst < 4U) inst = 4U;
                    if (inst > 30U) inst = 30U;
                    vel_200_per_s_ =
                        vel_200_per_s_ == 0U ? inst : (vel_200_per_s_ * 3U + inst + 2U) / 4U;
                }
                last_pos_sample_    = s.position_200;
                last_pos_sample_us_ = s.last_position_us;
            }
        }
    }
    uint8_t current_lead() const noexcept {
        if (vel_200_per_s_ == 0U) return default_lead_200;
        const uint32_t raw = static_cast<uint32_t>(
            (static_cast<uint64_t>(vel_200_per_s_) * lead_time_us + 500'000ULL) / 1'000'000ULL);
        if (raw < min_lead_200) return min_lead_200;
        if (raw > max_lead_200) return max_lead_200;
        return static_cast<uint8_t>(raw);
    }
    bool within_position_tolerance(uint8_t pos) const noexcept {
        return abs_diff(pos, target_200_) <= deadband_200;
    }
    bool target_reached_with_lead(uint8_t pos) const noexcept {
        const uint8_t lead = current_lead();
        return open_ ? (static_cast<uint16_t>(pos) + lead >= target_200_)
                     : (pos <= static_cast<uint16_t>(target_200_) + lead);
    }
    Action stop_at_target(uint64_t now) {
        phase_          = Phase::StopAtTarget;
        stop_requested_ = now;
        stop_seen_      = 0;
        stop_moving_    = true;
        stop_deadline_  = now + GarageCommands::lifetime_us;
        return {Kind::Send, DoorCommand::Stop, stop_deadline_};
    }
    Action poll_position(const GarageSnapshot& s, uint64_t now, bool moving) {
        if (phase_ == Phase::Choose) {
            if (!moving && !start_word_ && !force_stop_) {
                if (within_position_tolerance(s.position_200)) return finish(Kind::Settled);
                open_ = target_200_ > s.position_200;
                if (!open_ && s.obstruction_valid && s.obstruction_detected)
                    return finish(Kind::Cancel, Reason::Sensor);
                if (rest_seen_ && now >= rest_seen_ && now - rest_seen_ < settle_us) return {};
                if (now < ready_) return {};
                return direction(now);
            }
            if (moving && !force_stop_ && !start_word_) {
                if (s.state == DoorState::Opening && target_200_ > s.position_200) {
                    open_ = true;
                    if (target_reached_with_lead(s.position_200)) return stop_at_target(now);
                    phase_ = Phase::TrackPosition;
                    return {};
                }
                if (s.state == DoorState::Closing && target_200_ < s.position_200) {
                    open_ = false;
                    if (s.obstruction_valid && s.obstruction_detected)
                        return finish(Kind::Cancel, Reason::Sensor);
                    if (target_reached_with_lead(s.position_200)) return stop_at_target(now);
                    phase_ = Phase::TrackPosition;
                    return {};
                }
            }
            open_           = target_200_ > s.position_200;
            stop_requested_ = now;
            stop_seen_      = 0;
            stop_deadline_  = expires_;
            stop_moving_    = moving;
            phase_          = Phase::StopQueued;
            return {Kind::Send, DoorCommand::Stop, expires_, admission_ticks_};
        }
        if (phase_ == Phase::StopQueued || phase_ == Phase::WaitRest) {
            if (now >= stop_deadline_) return finish(Kind::Cancel, Reason::Expired);
            const auto after = phase_ == Phase::WaitRest ? stop_seen_ : stop_requested_;
            stop_moving_ |= moving;
            if (!moving && !start_word_ && s.last_state_us > after) {
                if (phase_ == Phase::StopQueued && stop_moving_ && s.state != DoorState::Open &&
                    s.state != DoorState::Closed)
                    return finish(Kind::Cancel, Reason::External);
                if (s.last_position_us <= after || s.last_position_us < s.last_state_us) return {};
                rest_seen_          = now;
                const uint64_t next = now + settle_us + GarageCommands::lifetime_us;
                direction_deadline_ = next < travel_deadline_ ? next : travel_deadline_;
                phase_              = Phase::Settle;
            }
            return {};
        }
        if (phase_ == Phase::Settle) {
            if (moving) return finish(Kind::Cancel, Reason::External);
            if (within_position_tolerance(s.position_200)) return finish(Kind::Settled);
            if (now - rest_seen_ < settle_us || now < ready_) return {};
            open_ = target_200_ > s.position_200;
            if (!open_ && s.obstruction_valid && s.obstruction_detected)
                return finish(Kind::Cancel, Reason::Sensor);
            return direction(now);
        }
        if (phase_ == Phase::DirectionQueued && s.last_state_us > direction_requested_) {
            if (!open_ && s.obstruction_valid && s.obstruction_detected)
                return finish(Kind::Cancel, Reason::Sensor);
            const DoorState expected = open_ ? DoorState::Opening : DoorState::Closing;
            const DoorState endpoint = open_ ? DoorState::Open : DoorState::Closed;
            if (s.state == endpoint) {
                if (s.last_position_us <= direction_requested_ ||
                    s.last_position_us < s.last_state_us)
                    return {};
                rest_seen_ = now;
                if (within_position_tolerance(s.position_200)) return finish(Kind::Settled);
                return finish(Kind::Cancel, Reason::TargetMissed);
            }
            if (s.state == expected) {
                if (target_reached_with_lead(s.position_200)) return stop_at_target(now);
                phase_ = Phase::TrackPosition;
                return {};
            }
            if (moving) return finish(Kind::Cancel, Reason::External);
        }
        if (phase_ == Phase::TrackPosition) {
            if (!open_ && s.obstruction_valid && s.obstruction_detected)
                return finish(Kind::Cancel, Reason::Sensor);
            if (!moving) {
                const DoorState endpoint = open_ ? DoorState::Open : DoorState::Closed;
                if (s.state == endpoint) {
                    if (s.last_position_us < s.last_state_us) return {};
                    rest_seen_ = now;
                    if (within_position_tolerance(s.position_200)) return finish(Kind::Settled);
                    return finish(Kind::Cancel, Reason::TargetMissed);
                }
                return finish(Kind::Cancel, Reason::External);
            }
            const DoorState expected = open_ ? DoorState::Opening : DoorState::Closing;
            if (s.state != expected) return finish(Kind::Cancel, Reason::External);
            if (target_reached_with_lead(s.position_200)) return stop_at_target(now);
            return {};
        }
        if (phase_ == Phase::StopAtTarget) {
            const auto after = stop_seen_ ? stop_seen_ : stop_requested_;
            if (!moving && s.last_state_us > after) {
                if (!stop_seen_ && s.state != DoorState::Open && s.state != DoorState::Closed)
                    return finish(Kind::Cancel, Reason::External);
                if (s.last_position_us <= after || s.last_position_us < s.last_state_us) return {};
                rest_seen_ = now;
                if (within_position_tolerance(s.position_200)) return finish(Kind::Settled);
                return finish(Kind::Cancel, Reason::TargetMissed);
            }
            return {};
        }
        return {};
    }
    Action direction(uint64_t now) {
        phase_                  = Phase::DirectionQueued;
        direction_requested_    = now;
        const uint64_t limit    = phase_deadline();
        const uint64_t max_cmd  = now + GarageCommands::lifetime_us;
        const uint64_t send_lim = limit < max_cmd ? limit : max_cmd;
        return {Kind::Send, open_ ? DoorCommand::OpenTarget : DoorCommand::CloseTarget, send_lim,
                send_lim == expires_ ? admission_ticks_ : 0};
    }
    Action finish(Kind kind, Reason reason = Reason::None) {
        pending_       = false;
        has_position_  = false;
        stop_moving_   = false;
        target_200_    = 0;
        vel_200_per_s_ = 0;
        phase_         = Phase::Idle;
        reason_        = reason;
        return {kind};
    }
    bool     pending_{}, open_{}, has_position_{}, fault_{}, force_stop_{}, stop_moving_{};
    bool     pos_sample_valid_{}, observed_moving_{};
    bool     fault_may_be_clear_{true};
    uint32_t fault_sequence_{}, plan_fault_sequence_{}, last_broadcasts_{};
    uint64_t last_broadcast_us_{};
    uint8_t  target_200_{}, last_pos_sample_{};
    uint32_t revision_{}, epoch_{}, vel_200_per_s_{};
    Phase    phase_{};
    uint16_t start_word_{};
    uint64_t start_at_{};
    Reason   reason_{};
    uint64_t admission_ticks_{}, expires_{}, travel_deadline_{}, direction_deadline_{}, ready_{},
        last_now_{}, stop_requested_{}, stop_seen_{}, rest_seen_{}, stop_deadline_{},
        direction_requested_{}, uncertain_until_{}, last_pos_sample_us_{};
};
} // namespace supramatic
