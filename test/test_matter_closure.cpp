// SPDX-License-Identifier: MIT
#include "logic/door_target.hpp"
#include "logic/matter_closure_mapping.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <tuple>

namespace {

using namespace supramatic;
using namespace supramatic::matter_closure;

GarageObservation fresh_observation(DoorState state, uint64_t now_us) {
    GarageObservation obs{};
    obs.responder_ready      = true;
    obs.published_us         = now_us;
    obs.garage.bus_seen      = true;
    obs.garage.last_bus_us   = now_us;
    obs.garage.state_valid   = true;
    obs.garage.last_state_us = now_us;
    obs.garage.state         = state;
    return obs;
}

void test_unavailable_fails_closed() {
    constexpr uint64_t now = 10'000'000;

    GarageObservation empty{};
    const auto        offline = map_state(empty, now, false, false);
    assert(!offline.ready_to_move && !offline.current_valid);
    assert(offline.position == Position::None && !offline.secure_state);
    assert(offline.main_state == MainState::Error && offline.target == Target::None);
    assert(evaluate_move_to(true, 1, false, false, empty, now, false, false) ==
           CommandAction::RejectInvalidInState);
    assert(evaluate_stop(empty, now, false, false) == CommandAction::RejectInvalidInState);

    auto stale                 = fresh_observation(DoorState::Closed, now);
    stale.garage.last_state_us = now - bus_max_age_us - 1;
    const auto stale_mapped    = map_state(stale, now, false, false);
    assert(!stale_mapped.current_valid && !stale_mapped.ready_to_move &&
           stale_mapped.main_state == MainState::Error);
    assert(evaluate_move_to(true, 1, false, false, stale, now, false, false) ==
           CommandAction::RejectInvalidInState);

    auto unknown = fresh_observation(DoorState::Unknown, now);
    assert(!map_state(unknown, now, false, false).current_valid);
    assert(!map_state(unknown, now, false, false).ready_to_move);

    auto valid = fresh_observation(DoorState::Closed, now);
    assert(!map_state(valid, now, true, false).ready_to_move);
    assert(!map_state(valid, now, false, true).ready_to_move);
    assert(evaluate_stop(valid, now, true, false) == CommandAction::RejectInvalidInState);
    assert(evaluate_stop(valid, now, false, true) == CommandAction::RejectInvalidInState);
}

void test_state_and_position_mapping() {
    constexpr uint64_t now = 20'000'000;

    const auto closed = map_state(fresh_observation(DoorState::Closed, now), now, false, false);
    assert(closed.ready_to_move && closed.current_valid);
    assert(closed.position == Position::FullyClosed && closed.secure_state);
    assert(closed.main_state == MainState::Stopped && closed.target == Target::None);

    const auto open = map_state(fresh_observation(DoorState::Open, now), now, false, false);
    assert(open.ready_to_move && open.current_valid);
    assert(open.position == Position::FullyOpened && !open.secure_state);
    assert(open.main_state == MainState::Stopped && open.target == Target::None);

    for (const auto state : {DoorState::Stopped, DoorState::HalfOpen, DoorState::Vent}) {
        const auto partial = map_state(fresh_observation(state, now), now, false, false);
        assert(partial.ready_to_move && partial.current_valid);
        assert(partial.position == Position::PartiallyOpened && !partial.secure_state);
        assert(partial.main_state == MainState::Stopped && partial.target == Target::None);
    }

    const auto opening = map_state(fresh_observation(DoorState::Opening, now), now, false, false);
    assert(opening.ready_to_move && opening.current_valid);
    assert(opening.position == Position::PartiallyOpened && !opening.secure_state);
    assert(opening.main_state == MainState::Moving && opening.target == Target::Open);

    const auto closing = map_state(fresh_observation(DoorState::Closing, now), now, false, false);
    assert(closing.ready_to_move && closing.current_valid);
    assert(closing.position == Position::PartiallyOpened && !closing.secure_state);
    assert(closing.main_state == MainState::Moving && closing.target == Target::Close);

    auto pending_obs                    = fresh_observation(DoorState::Closed, now);
    pending_obs.door_control.pending    = true;
    pending_obs.door_control.open       = true;
    pending_obs.door_control.expires_us = now + 500'000;
    const auto waiting                  = map_state(pending_obs, now, false, false);
    assert(waiting.ready_to_move && waiting.main_state == MainState::WaitingForMotion);
    assert(waiting.target == Target::Open && waiting.position == Position::FullyClosed);

    pending_obs.door_control.expires_us = now;
    const auto expired                  = map_state(pending_obs, now, false, false);
    assert(expired.main_state == MainState::Stopped && expired.target == Target::None);
}

void test_errors_obstruction_and_commands() {
    constexpr uint64_t now = 30'000'000;

    auto valid = fresh_observation(DoorState::Closed, now);
    assert(evaluate_move_to(false, 1, false, false, valid, now, false, false) ==
           CommandAction::RejectInvalidCommand);
    assert(evaluate_move_to(true, 1, true, false, valid, now, false, false) ==
           CommandAction::RejectConstraintError);
    assert(evaluate_move_to(true, 1, false, true, valid, now, false, false) ==
           CommandAction::RejectConstraintError);
    assert(evaluate_move_to(true, 2, false, false, valid, now, false, false) ==
           CommandAction::RejectConstraintError);
    assert(evaluate_move_to(true, 1, false, false, valid, now, false, false) ==
           CommandAction::AcceptOpen);
    assert(evaluate_move_to(true, 0, false, false, valid, now, false, false) ==
           CommandAction::AcceptClose);
    assert(evaluate_stop(valid, now, false, false) == CommandAction::AcceptStop);

    auto obstructed                        = fresh_observation(DoorState::Open, now);
    obstructed.garage.obstruction_valid    = true;
    obstructed.garage.obstruction_detected = true;
    const auto obstructed_state            = map_state(obstructed, now, false, false);
    assert(!obstructed_state.ready_to_move && obstructed_state.main_state == MainState::Error);
    assert(evaluate_move_to(true, 0, false, false, obstructed, now, false, false) ==
           CommandAction::RejectInvalidInState);
    assert(evaluate_move_to(true, 1, false, false, obstructed, now, false, false) ==
           CommandAction::AcceptOpen);

    auto faulted                        = fresh_observation(DoorState::Stopped, now);
    faulted.garage.actuator_error_valid = true;
    faulted.garage.actuator_error       = true;
    const auto faulted_state            = map_state(faulted, now, false, false);
    assert(!faulted_state.ready_to_move && faulted_state.main_state == MainState::Error);
    assert(faulted_state.position == Position::PartiallyOpened);

    // Moving during a drive-initiated fault return (or obstruction) must report MainState::Moving
    // so CHIP's ClosureControlCluster::HandleStop invokes HandleStopCommand instead of no-oping,
    // while MoveTo / SetTarget / Step stay blocked so a fault reversal cannot be overridden.
    for (const auto moving_state : {DoorState::Opening, DoorState::Closing, DoorState::MovingToHalf,
                                    DoorState::MovingToVent}) {
        auto fault_moving                        = fresh_observation(moving_state, now);
        fault_moving.garage.actuator_error_valid = true;
        fault_moving.garage.actuator_error       = true;
        fault_moving.garage.position_valid       = true;
        fault_moving.garage.position_200         = 100;
        fault_moving.garage.last_position_us     = now;
        const auto mapped                        = map_state(fault_moving, now, false, false);
        assert(mapped.main_state == MainState::Moving && !mapped.ready_to_move);
        assert(evaluate_stop(fault_moving, now, false, false) == CommandAction::AcceptStop);
        assert(evaluate_move_to(true, 0, false, false, fault_moving, now, false, false) ==
               CommandAction::RejectInvalidInState);
        assert(evaluate_move_to(true, 1, false, false, fault_moving, now, false, false) ==
               CommandAction::RejectInvalidInState);
        assert(evaluate_set_target(true, 10000, false, false, fault_moving, now, false, false)
                   .action == CommandAction::RejectInvalidInState);
        assert(evaluate_step(true, 1, dimension_step_value_100ths, false, fault_moving, now, false,
                             false)
                   .action == CommandAction::RejectInvalidInState);
    }

    // A pending recovery goal with the error bit set reports WaitingForMotion so Stop cancels it.
    auto fault_pending                    = faulted;
    fault_pending.door_control.pending    = true;
    fault_pending.door_control.open       = true;
    fault_pending.door_control.expires_us = now + 500'000;
    const auto fault_waiting              = map_state(fault_pending, now, false, false);
    assert(fault_waiting.main_state == MainState::WaitingForMotion && !fault_waiting.ready_to_move);
}

void test_dimension_mapping_and_commands() {
    constexpr uint64_t now = 40'000'000;

    // Missing or stale position fails closed.
    const auto no_pos = fresh_observation(DoorState::Closed, now);
    assert(!map_dimension_state(no_pos, now, false, false).current_valid);
    assert(evaluate_set_target(true, 5000, false, false, no_pos, now, false, false).action ==
           CommandAction::RejectInvalidInState);

    auto closed                    = fresh_observation(DoorState::Closed, now);
    closed.garage.position_valid   = true;
    closed.garage.position_200     = 0;
    closed.garage.last_position_us = now;
    const auto dim_closed          = map_dimension_state(closed, now, false, false);
    assert(dim_closed.current_valid && dim_closed.current_position_100ths == 10000);
    assert(!dim_closed.target_valid);

    auto open                    = fresh_observation(DoorState::Open, now);
    open.garage.position_valid   = true;
    open.garage.position_200     = 200;
    open.garage.last_position_us = now;
    const auto dim_open          = map_dimension_state(open, now, false, false);
    assert(dim_open.current_valid && dim_open.current_position_100ths == 0);

    // 33% open (position_200 = 66) -> 67% closed (6700 in Matter Percent100ths).
    auto partial                    = fresh_observation(DoorState::Stopped, now);
    partial.garage.position_valid   = true;
    partial.garage.position_200     = 66;
    partial.garage.last_position_us = now;
    partial.door_control            = {true, true, 1, now + 500'000, true, 66};
    const auto dim_partial          = map_dimension_state(partial, now, false, false);
    assert(dim_partial.current_valid && dim_partial.current_position_100ths == 6700);
    assert(dim_partial.target_valid && dim_partial.target_position_100ths == 6700);
    // ClosureControl OverallTargetState stays None for intermediate percentage moves.
    const auto closure_partial = map_state(partial, now, false, false);
    assert(closure_partial.main_state == MainState::WaitingForMotion);
    assert(closure_partial.target == Target::None);

    // Expired position, fault, inhibited, !has_position, and Opening/Closing fallbacks.
    auto stale_pos                    = partial;
    stale_pos.garage.last_position_us = now - bus_max_age_us - 1;
    assert(!map_dimension_state(stale_pos, now, false, false).current_valid);
    assert(!map_dimension_state(partial, now, true, false).current_valid);
    assert(!map_dimension_state(partial, now, false, true).current_valid);
    assert(evaluate_step(true, 1, 50, false, stale_pos, now, false, false).action ==
           CommandAction::RejectInvalidInState);

    auto open_goal           = partial;
    open_goal.door_control   = {true, true, 2, now + 500'000, false, 0};
    const auto dim_open_goal = map_dimension_state(open_goal, now, false, false);
    assert(dim_open_goal.target_valid && dim_open_goal.target_position_100ths == 0);
    auto close_goal           = partial;
    close_goal.door_control   = {true, false, 3, now + 500'000, false, 0};
    const auto dim_close_goal = map_dimension_state(close_goal, now, false, false);
    assert(dim_close_goal.target_valid && dim_close_goal.target_position_100ths == 10000);

    auto opening_idle         = partial;
    opening_idle.door_control = {};
    opening_idle.garage.state = DoorState::Opening;
    assert(map_dimension_state(opening_idle, now, false, false).target_position_100ths == 0);
    opening_idle.garage.state = DoorState::Closing;
    assert(map_dimension_state(opening_idle, now, false, false).target_position_100ths == 10000);

    // SetTarget validation and conversion (0 = open -> 200, 10000 = closed -> 0, 6700 -> 66).
    assert(evaluate_set_target(false, 0, false, false, partial, now, false, false).action ==
           CommandAction::RejectInvalidCommand);
    assert(evaluate_set_target(true, 10001, false, false, partial, now, false, false).action ==
           CommandAction::RejectConstraintError);
    assert(evaluate_set_target(true, 5000, true, false, partial, now, false, false).action ==
           CommandAction::RejectConstraintError);
    assert(evaluate_set_target(true, 5000, false, true, partial, now, false, false).action ==
           CommandAction::RejectConstraintError);
    const auto open_res = evaluate_set_target(true, 0, false, false, partial, now, false, false);
    assert(open_res.action == CommandAction::AcceptPosition && open_res.target_200 == 200);
    const auto close_res =
        evaluate_set_target(true, 10000, false, false, partial, now, false, false);
    assert(close_res.action == CommandAction::AcceptPosition && close_res.target_200 == 0);
    const auto pct33_res =
        evaluate_set_target(true, 6700, false, false, partial, now, false, false);
    assert(pct33_res.action == CommandAction::AcceptPosition && pct33_res.target_200 == 66);
    // Endpoint snap aligns SetTarget/Step with submit_door_position().
    assert(evaluate_set_target(true, 9700, false, false, partial, now, false, false).target_200 ==
           0);
    assert(evaluate_set_target(true, 300, false, false, partial, now, false, false).target_200 ==
           200);

    // Obstruction blocks closing direction while still allowing opening, including snapped-to-0
    // targets.
    auto obstructed                        = partial;
    obstructed.garage.obstruction_valid    = true;
    obstructed.garage.obstruction_detected = true;
    assert(evaluate_set_target(true, 8000, false, false, obstructed, now, false, false).action ==
           CommandAction::RejectInvalidInState);
    assert(evaluate_set_target(true, 4000, false, false, obstructed, now, false, false).action ==
           CommandAction::AcceptPosition);
    obstructed.garage.position_200 = 2; // 1% open
    assert(evaluate_set_target(true, 9700, false, false, obstructed, now, false, false).action ==
           CommandAction::RejectInvalidInState);

    // Step validation, clamping, and obstruction: Decrease opens, Increase closes.
    assert(evaluate_step(true, 0, 50, false, partial, now, false, false).action ==
           CommandAction::RejectConstraintError);
    assert(evaluate_step(true, 1, 0, false, partial, now, false, false).action ==
           CommandAction::RejectConstraintError);
    assert(evaluate_step(true, 1, 50, true, partial, now, false, false).action ==
           CommandAction::RejectConstraintError);
    const auto step_open = evaluate_step(false, 20, 50, false, partial, now, false, false);
    assert(step_open.action == CommandAction::AcceptPosition && step_open.target_200 == 86);
    const auto step_close = evaluate_step(true, 20, 50, false, partial, now, false, false);
    assert(step_close.action == CommandAction::AcceptPosition && step_close.target_200 == 46);
    const auto step_clamp_open = evaluate_step(false, 500, 50, false, partial, now, false, false);
    assert(step_clamp_open.action == CommandAction::AcceptPosition &&
           step_clamp_open.target_200 == 200);
    const auto step_clamp_close = evaluate_step(true, 500, 50, false, partial, now, false, false);
    assert(step_clamp_close.action == CommandAction::AcceptPosition &&
           step_clamp_close.target_200 == 0);
    obstructed.garage.position_200 = 66;
    assert(evaluate_step(true, 1, 50, false, obstructed, now, false, false).action ==
           CommandAction::RejectInvalidInState);
    assert(evaluate_step(false, 1, 50, false, obstructed, now, false, false).action ==
           CommandAction::AcceptPosition);

    // Single advertised StepValue moves from rest exceed DoorTarget::deadband_200 at 50% and
    // from both endpoints so a single step triggers actual door motion.
    for (const auto& [start_state, start_pos, increase, expected_cmd] : {
             std::tuple{DoorState::Stopped, uint8_t{100}, true, DoorCommand::CloseTarget},
             std::tuple{DoorState::Stopped, uint8_t{100}, false, DoorCommand::OpenTarget},
             std::tuple{DoorState::Closed, uint8_t{0}, false, DoorCommand::OpenTarget},
             std::tuple{DoorState::Open, uint8_t{200}, true, DoorCommand::CloseTarget},
         }) {
        auto obs                        = fresh_observation(start_state, now);
        obs.garage.position_valid       = true;
        obs.garage.position_200         = start_pos;
        obs.garage.last_position_us     = now;
        obs.garage.actuator_error_valid = true;
        obs.garage.last_error_us        = now;
        const auto res =
            evaluate_step(increase, 1, dimension_step_value_100ths, false, obs, now, false, false);
        assert(res.action == CommandAction::AcceptPosition);
        DoorTarget planner;
        planner.request_position(res.target_200, false, now, now + GarageCommands::lifetime_us, 1,
                                 7);
        obs.garage.last_bus_us = obs.garage.last_state_us = obs.garage.last_position_us =
            obs.garage.last_error_us                      = now + DoorTarget::debounce_us;
        const auto action = planner.poll(obs.garage, now + DoorTarget::debounce_us, 7, true);
        assert(action.kind == DoorTarget::Kind::Send && action.command == expected_cmd);
    }
}

static_assert(matter_closure::endpoint_snap_200 == supramatic::DoorTarget::endpoint_snap_200);
static_assert(matter_closure::dimension_step_value_100ths %
                  matter_closure::dimension_resolution_100ths ==
              0);
static_assert(matter_closure::dimension_step_value_100ths /
                  matter_closure::dimension_resolution_100ths >
              supramatic::DoorTarget::deadband_200);
static_assert(matter_closure::dimension_step_value_100ths /
                  matter_closure::dimension_resolution_100ths >
              supramatic::DoorTarget::endpoint_snap_200);

} // namespace

int main() {
    test_unavailable_fails_closed();
    test_state_and_position_mapping();
    test_errors_obstruction_and_commands();
    test_dimension_mapping_and_commands();
    std::puts("Matter closure mapping tests passed");
    return 0;
}
