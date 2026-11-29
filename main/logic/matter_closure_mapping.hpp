// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Pure host-testable mapping between bounded HCP garage observations and Matter 1.5
// ClosureControl state/commands (Feature::kPositioning only: Open/Close/Stop).
#include "garage_state.hpp"
#include <cstdint>

namespace supramatic::matter_closure {

enum class MainState : uint8_t {
    Stopped          = 0,
    Moving           = 1,
    WaitingForMotion = 2,
    Error            = 3,
};

enum class Position : uint8_t {
    FullyClosed     = 0,
    FullyOpened     = 1,
    PartiallyOpened = 2,
    None            = 0xFF,
};

enum class Target : uint8_t {
    Close = 0,
    Open  = 1,
    None  = 0xFF,
};

enum class CommandAction : uint8_t {
    AcceptOpen,
    AcceptClose,
    AcceptStop,
    RejectInvalidCommand,
    RejectConstraintError,
    RejectInvalidInState,
};

struct ClosureState {
    bool      ready_to_move{};
    bool      current_valid{};
    Position  position{Position::None};
    bool      secure_state{};
    MainState main_state{MainState::Error};
    Target    target{Target::None};

    bool operator==(const ClosureState& other) const noexcept {
        return ready_to_move == other.ready_to_move && current_valid == other.current_valid &&
               position == other.position && secure_state == other.secure_state &&
               main_state == other.main_state && target == other.target;
    }
    bool operator!=(const ClosureState& other) const noexcept { return !(*this == other); }
};

inline bool door_feedback_available(const GarageObservation& observation, uint64_t now_us,
                                    bool fault, bool inhibited) noexcept {
    return !fault && !inhibited && bus_contact_fresh(observation, now_us) &&
           state_fresh(observation.garage, now_us, bus_max_age_us) &&
           observation.garage.state != DoorState::Unknown;
}

inline ClosureState map_state(const GarageObservation& observation, uint64_t now_us, bool fault,
                              bool inhibited) noexcept {
    if (!door_feedback_available(observation, now_us, fault, inhibited)) {
        return {};
    }

    ClosureState result{};
    const auto   door = observation.garage.state;
    const bool   has_error =
        (observation.garage.actuator_error_valid && observation.garage.actuator_error) ||
        (observation.garage.obstruction_valid && observation.garage.obstruction_detected);

    result.current_valid = true;
    switch (door) {
    case DoorState::Closed:
        result.position = Position::FullyClosed;
        break;
    case DoorState::Open:
        result.position = Position::FullyOpened;
        break;
    default:
        result.position = Position::PartiallyOpened;
        break;
    }
    result.secure_state = (result.position == Position::FullyClosed);

    const bool moving = (door == DoorState::Opening || door == DoorState::Closing ||
                         door == DoorState::MovingToHalf || door == DoorState::MovingToVent);
    const bool goal_pending =
        observation.door_control.pending && observation.door_control.expires_us > now_us;

    if (has_error)
        result.main_state = MainState::Error;
    else if (moving)
        result.main_state = MainState::Moving;
    else if (goal_pending)
        result.main_state = MainState::WaitingForMotion;
    else
        result.main_state = MainState::Stopped;

    if (goal_pending)
        result.target = observation.door_control.open ? Target::Open : Target::Close;
    else if (door == DoorState::Opening)
        result.target = Target::Open;
    else if (door == DoorState::Closing)
        result.target = Target::Close;
    else
        result.target = Target::None;

    result.ready_to_move = !has_error;
    return result;
}

inline CommandAction evaluate_move_to(bool has_position, uint8_t target_position, bool has_latch,
                                      bool has_speed, const GarageObservation& observation,
                                      uint64_t now_us, bool fault, bool inhibited) noexcept {
    if (!has_position) return CommandAction::RejectInvalidCommand;
    if (has_latch || has_speed) return CommandAction::RejectConstraintError;
    if (target_position > static_cast<uint8_t>(Target::Open))
        return CommandAction::RejectConstraintError;
    if (!door_feedback_available(observation, now_us, fault, inhibited))
        return CommandAction::RejectInvalidInState;
    if (target_position == static_cast<uint8_t>(Target::Close) &&
        observation.garage.obstruction_valid && observation.garage.obstruction_detected) {
        return CommandAction::RejectInvalidInState;
    }
    return target_position == static_cast<uint8_t>(Target::Open) ? CommandAction::AcceptOpen
                                                                 : CommandAction::AcceptClose;
}

inline CommandAction evaluate_stop(const GarageObservation& observation, uint64_t now_us,
                                   bool fault, bool inhibited) noexcept {
    return door_feedback_available(observation, now_us, fault, inhibited)
               ? CommandAction::AcceptStop
               : CommandAction::RejectInvalidInState;
}

} // namespace supramatic::matter_closure
