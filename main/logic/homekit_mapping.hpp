// SPDX-License-Identifier: MIT
#pragma once
#include "garage_state.hpp"

namespace supramatic::homekit {
inline constexpr uint64_t feedback_max_age_us = bus_max_age_us;
inline constexpr uint64_t worker_max_age_us   = bus_worker_max_age_us;

enum class UnavailableReason : uint8_t {
    None,
    ResponderMissing,
    WorkerStale,
    BusStale,
    FeedbackStale,
    ErrorUnknown,
    ActuatorError,
    StateUnknown,
    TargetUnknown,
    ObstructionUnknown
};
struct DoorValue {
    bool              available = false;
    uint8_t           value     = 0; // meaningful only when available
    UnavailableReason reason    = UnavailableReason::StateUnknown;
};
enum class ObstructionSource : uint8_t { Unavailable, DriveFaultProxy, Sensor };
inline const char* obstruction_source_name(ObstructionSource source) noexcept {
    switch (source) {
    case ObstructionSource::DriveFaultProxy:
        return "drive_fault_proxy";
    case ObstructionSource::Sensor:
        return "sensor";
    default:
        return "unavailable";
    }
}
struct GarageValues {
    DoorValue         current, target, obstruction;
    ObstructionSource obstruction_source = ObstructionSource::Unavailable;
};

inline DoorValue current_door_value(const GarageSnapshot& snapshot, uint64_t now_us,
                                    uint64_t maximum_age_us) noexcept {
    if (!state_fresh(snapshot, now_us, maximum_age_us))
        return {false, 0, UnavailableReason::FeedbackStale};
    switch (snapshot.state) {
    case DoorState::Open:
        return {true, 0, UnavailableReason::None};
    case DoorState::Closed:
        return {true, 1, UnavailableReason::None};
    case DoorState::Opening:
        return {true, 2, UnavailableReason::None};
    case DoorState::Closing:
        return {true, 3, UnavailableReason::None};
    case DoorState::Stopped:
    case DoorState::HalfOpen:
    case DoorState::Vent:
        return {true, 4, UnavailableReason::None};
    default:
        return {false, 0, UnavailableReason::StateUnknown};
    }
}

inline GarageValues garage_values(const GarageObservation& observation, uint64_t now_us) noexcept {
    const auto&       s     = observation.garage;
    UnavailableReason fault = UnavailableReason::None;
    if (!observation.responder_ready)
        fault = UnavailableReason::ResponderMissing;
    else if (!observation_fresh(true, observation.published_us, now_us, worker_max_age_us))
        fault = UnavailableReason::WorkerStale;
    else if (!observation_fresh(s.bus_seen, s.last_bus_us, now_us, feedback_max_age_us))
        fault = UnavailableReason::BusStale;
    else if (!observation_fresh(s.actuator_error_valid, s.last_error_us, now_us,
                                feedback_max_age_us))
        fault = UnavailableReason::ErrorUnknown;
    if (fault != UnavailableReason::None) {
        const DoorValue unavailable{false, 0, fault};
        return {unavailable, unavailable, unavailable};
    }
    GarageValues values;
    values.current = current_door_value(s, now_us, feedback_max_age_us);
    values.target  = {false, 0, UnavailableReason::TargetUnknown};
    if (values.current.available && values.current.value <= 3) {
        // Observed end position or direction, never a saved/requested command.
        values.target = {true, static_cast<uint8_t>(values.current.value % 2),
                         UnavailableReason::None};
    }
    values.obstruction = {false, 0, UnavailableReason::ObstructionUnknown};
    // Owner-selected conservative HAP policy: a fresh drive fault is a blocking
    // indication, not a decoded cause or an independent obstruction sensor.
    if (s.actuator_error || !s.obstruction_valid) {
        values.obstruction        = {true, static_cast<uint8_t>(s.actuator_error),
                                     UnavailableReason::None};
        values.obstruction_source = ObstructionSource::DriveFaultProxy;
    } else if (observation_fresh(true, s.last_obstruction_us, now_us, feedback_max_age_us)) {
        values.obstruction        = {true, static_cast<uint8_t>(s.obstruction_detected),
                                     UnavailableReason::None};
        values.obstruction_source = ObstructionSource::Sensor;
    }
    return values;
}

// HAP-owner presentation only: requested goals are distinct from actual state.
// A commanded intermediate stop does not cancel a bounded owner target. Only
// the HCP worker schedules continuation; this mapper never submits commands.
class GarageMapper {
public:
    static constexpr uint64_t request_lifetime_us = 2'000'000;

    // Call only after command admission. This stores no executable bus intent.
    void admitted_target(uint8_t target, const GarageObservation& observation, uint64_t now_us,
                         uint32_t revision = 0) noexcept {
        if (target > 1) return;
        const auto values = update(observation, now_us);
        if (!values.current.available) return;
        request_active_     = true;
        requested_          = target;
        requested_us_       = now_us;
        requested_revision_ = revision;
        requested_fault_    = observation.garage.actuator_error;
    }

    void admitted_stop(uint32_t revision) noexcept {
        request_active_ = false;
        stop_revision_  = revision;
    }

    bool current_available() const noexcept { return current_available_; }

    bool goal_pending(const DoorControlStatus& control, uint64_t now_us) const noexcept {
        return request_active_ ||
               (!stop_revision_ && control.pending && now_us < control.expires_us);
    }

    GarageValues update(const GarageObservation& observation, uint64_t now_us) noexcept {
        if (sampled_ &&
            (now_us < last_update_us_ || now_us - last_update_us_ > feedback_max_age_us))
            forget_target();
        sampled_        = true;
        last_update_us_ = now_us;
        auto values     = garage_values(observation, now_us);
        if (!values.current.available) {
            forget_target();
        } else {
            if (values.target.available) observed_target_ = values.target;
            if (request_active_ &&
                ((observation.garage.actuator_error && !requested_fault_) ||
                 now_us < requested_us_ || now_us - requested_us_ >= request_lifetime_us))
                request_active_ = false;
            const auto& control = observation.door_control;
            if (stop_revision_ && control.revision &&
                static_cast<int32_t>(control.revision - stop_revision_) >= 0)
                stop_revision_ = 0;
            const bool acknowledged =
                requested_revision_ && control.revision &&
                static_cast<int32_t>(control.revision - requested_revision_) >= 0;
            if (request_active_ && acknowledged) request_active_ = false;
            if (request_active_ && observation.garage.last_state_us > requested_us_) {
                if (values.target.available && values.target.value == requested_) {
                    request_active_ = false; // Drive feedback confirms the admitted direction.
                }
            }
            values.target = request_active_ ? DoorValue{true, requested_, UnavailableReason::None}
                                            : observed_target_;
            if (!request_active_ && goal_pending(control, now_us))
                values.target = {true, static_cast<uint8_t>(control.open ? 0 : 1),
                                 UnavailableReason::None};
            current_available_ = true;
        }
        return values;
    }

private:
    void forget_target() noexcept {
        observed_target_   = {false, 0, UnavailableReason::TargetUnknown};
        request_active_    = false;
        stop_revision_     = 0;
        current_available_ = false;
    }
    DoorValue observed_target_{false, 0, UnavailableReason::TargetUnknown};
    bool      sampled_{}, current_available_{};
    uint64_t  last_update_us_{};
    bool      request_active_{}, requested_fault_{};
    uint8_t   requested_{};
    uint64_t  requested_us_{};
    uint32_t  requested_revision_{};
    uint32_t  stop_revision_{};
};
inline constexpr bool accepts_target(uint8_t) noexcept { return false; }
} // namespace supramatic::homekit
