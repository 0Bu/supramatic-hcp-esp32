// SPDX-License-Identifier: AGPL-3.0-only
#include "logic/matter_closure_mapping.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>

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
}

} // namespace

int main() {
    test_unavailable_fails_closed();
    test_state_and_position_mapping();
    test_errors_obstruction_and_commands();
    std::puts("Matter closure mapping tests passed");
    return 0;
}
