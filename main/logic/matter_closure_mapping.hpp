// SPDX-License-Identifier: MIT
#pragma once
// Pure host-testable mapping between bounded HCP garage observations and Matter 1.5
// ClosureControl (Open/Close/Stop) and ClosureDimension (0=open .. 10000=closed) state/commands.
#include "garage_state.hpp"
#include <cstdint>

namespace supramatic::matter_closure {

inline constexpr uint16_t dimension_resolution_100ths = 50U;  // 0.50 % = 1 position_200 unit
inline constexpr uint8_t  endpoint_snap_200           = 6U;   // 3 %, must match DoorTarget
inline constexpr uint16_t dimension_step_value_100ths = 500U; // 5.00 % = 10 units (> 3 % deadband)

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
    AcceptPosition,
    RejectInvalidCommand,
    RejectConstraintError,
    RejectInvalidInState,
};

struct DimensionState {
    bool     current_valid{};
    uint16_t current_position_100ths{}; // 0 = FullyOpened, 10000 = FullyClosed
    bool     target_valid{};
    uint16_t target_position_100ths{};

    bool operator==(const DimensionState& other) const noexcept {
        return current_valid == other.current_valid &&
               current_position_100ths == other.current_position_100ths &&
               target_valid == other.target_valid &&
               target_position_100ths == other.target_position_100ths;
    }
    bool operator!=(const DimensionState& other) const noexcept { return !(*this == other); }
};

struct DimensionCommandResult {
    CommandAction action{};
    uint8_t       target_200{};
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

inline bool drive_fault_active(const GarageObservation& observation) noexcept {
    return observation.garage.actuator_error_valid && observation.garage.actuator_error;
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

    if (moving)
        result.main_state = MainState::Moving;
    else if (goal_pending)
        result.main_state = MainState::WaitingForMotion;
    else if (has_error)
        result.main_state = MainState::Error;
    else
        result.main_state = MainState::Stopped;

    if (goal_pending)
        result.target = observation.door_control.has_position
                            ? Target::None
                            : (observation.door_control.open ? Target::Open : Target::Close);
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
    if (drive_fault_active(observation)) return CommandAction::RejectInvalidInState;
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

inline uint16_t position_200_to_matter_100ths(uint8_t pos_200) noexcept {
    const uint16_t clamped = pos_200 > 200U ? 200U : pos_200;
    return static_cast<uint16_t>((200U - clamped) * dimension_resolution_100ths);
}

inline uint8_t matter_100ths_to_position_200(uint16_t pos_100ths) noexcept {
    const uint16_t clamped = pos_100ths > 10000U ? 10000U : pos_100ths;
    return static_cast<uint8_t>(200U - (clamped + 25U) / dimension_resolution_100ths);
}

inline DimensionState map_dimension_state(const GarageObservation& observation, uint64_t now_us,
                                          bool fault, bool inhibited) noexcept {
    if (!door_feedback_available(observation, now_us, fault, inhibited) ||
        !position_fresh(observation.garage, now_us, bus_max_age_us)) {
        return {};
    }
    DimensionState result{};
    result.current_valid           = true;
    result.current_position_100ths = position_200_to_matter_100ths(observation.garage.position_200);
    const bool goal_pending =
        observation.door_control.pending && observation.door_control.expires_us > now_us;
    if (goal_pending) {
        result.target_valid = true;
        result.target_position_100ths =
            observation.door_control.has_position
                ? position_200_to_matter_100ths(observation.door_control.target_200)
                : (observation.door_control.open ? 0U : 10000U);
    } else if (observation.garage.state == DoorState::Opening) {
        result.target_valid           = true;
        result.target_position_100ths = 0U;
    } else if (observation.garage.state == DoorState::Closing) {
        result.target_valid           = true;
        result.target_position_100ths = 10000U;
    }
    return result;
}

inline uint8_t canonical_position_200(uint8_t pos_200) noexcept {
    if (pos_200 <= endpoint_snap_200) return 0U;
    if (pos_200 >= 200U - endpoint_snap_200) return 200U;
    return pos_200;
}

inline DimensionCommandResult evaluate_set_target(bool has_position, uint16_t position_100ths,
                                                  bool has_latch, bool has_speed,
                                                  const GarageObservation& observation,
                                                  uint64_t now_us, bool fault,
                                                  bool inhibited) noexcept {
    if (!has_position) return {CommandAction::RejectInvalidCommand, 0};
    if (has_latch || has_speed || position_100ths > 10000U)
        return {CommandAction::RejectConstraintError, 0};
    if (!door_feedback_available(observation, now_us, fault, inhibited) ||
        !position_fresh(observation.garage, now_us, bus_max_age_us) ||
        drive_fault_active(observation))
        return {CommandAction::RejectInvalidInState, 0};
    const uint8_t target_200 =
        canonical_position_200(matter_100ths_to_position_200(position_100ths));
    if ((target_200 == 0U || target_200 < observation.garage.position_200) &&
        observation.garage.obstruction_valid && observation.garage.obstruction_detected) {
        return {CommandAction::RejectInvalidInState, 0};
    }
    return {CommandAction::AcceptPosition, target_200};
}

inline DimensionCommandResult evaluate_step(bool increase, uint16_t number_of_steps,
                                            uint16_t step_value, bool has_speed,
                                            const GarageObservation& observation, uint64_t now_us,
                                            bool fault, bool inhibited) noexcept {
    if (number_of_steps == 0 || step_value == 0 || has_speed)
        return {CommandAction::RejectConstraintError, 0};
    if (!door_feedback_available(observation, now_us, fault, inhibited) ||
        !position_fresh(observation.garage, now_us, bus_max_age_us) ||
        drive_fault_active(observation))
        return {CommandAction::RejectInvalidInState, 0};
    const uint32_t current = position_200_to_matter_100ths(observation.garage.position_200);
    const uint32_t delta   = static_cast<uint32_t>(number_of_steps) * step_value;
    const uint16_t next_100ths =
        increase ? static_cast<uint16_t>(current + delta > 10000U ? 10000U : current + delta)
                 : static_cast<uint16_t>(current > delta ? current - delta : 0U);
    const uint8_t target_200 = canonical_position_200(matter_100ths_to_position_200(next_100ths));
    if ((target_200 == 0U || target_200 < observation.garage.position_200) &&
        observation.garage.obstruction_valid && observation.garage.obstruction_detected) {
        return {CommandAction::RejectInvalidInState, 0};
    }
    return {CommandAction::AcceptPosition, target_200};
}

} // namespace supramatic::matter_closure
