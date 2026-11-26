// SPDX-License-Identifier: AGPL-3.0-only
#include "logic/door_target.hpp"
#include "logic/door_receipt.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace supramatic;
namespace {
constexpr uint64_t base = 10'000'000;
GarageSnapshot     snapshot(DoorState state, uint64_t now, bool fault = false) {
    GarageSnapshot s;
    s.bus_seen = s.state_valid = s.actuator_error_valid = true;
    s.state                                             = state;
    s.actuator_error                                    = fault;
    s.last_bus_us = s.last_state_us = s.last_error_us = now;
    return s;
}
void command_receipt() {
    DoorReceipt receipt;
    const auto  expires = base + GarageCommands::lifetime_us;
    receipt.begin(7, DoorCommand::Open, base, expires, 3);
    receipt.stage(true);
    GarageObservation feedback{snapshot(DoorState::Opening, base), true};
    feedback.garage.raw_feedback_valid = true;
    feedback.garage.last_broadcast_us  = base;
    feedback.counters.broadcasts       = UINT32_MAX;
    receipt.observe(feedback, base + 1, 3);
    assert(receipt.status().state == DoorReceiptState::Staged);
    // ULP timestamps can be remapped later without a new physical broadcast.
    feedback.garage.last_broadcast_us = feedback.garage.last_state_us = base + 5;
    receipt.observe(feedback, base + 5, 3);
    assert(receipt.status().state == DoorReceiptState::Staged);
    // A new frame with no state register must not refresh the earlier direction.
    feedback.garage.last_broadcast_us = base + 10;
    receipt.observe(feedback, base + 10, 4);
    assert(receipt.status().state == DoorReceiptState::Staged);
    feedback.garage.last_state_us = base + 10;
    feedback.responder_ready      = false;
    receipt.observe(feedback, base + 10, 4);
    assert(receipt.status().state == DoorReceiptState::Staged);
    feedback.responder_ready = true;
    receipt.observe(feedback, base + 10, 4);
    assert(receipt.status().state == DoorReceiptState::DirectionObserved);
    feedback.garage.state         = DoorState::Open;
    feedback.garage.last_state_us = feedback.garage.last_broadcast_us = base + 20;
    receipt.observe(feedback, base + 20, 5);
    assert(receipt.status().state == DoorReceiptState::TargetObserved);

    receipt.begin(8, DoorCommand::Stop, base + 20, expires, 5);
    receipt.stage(true);
    receipt.observe(feedback, base + 20, 5);
    assert(receipt.status().revision == 8 && receipt.status().state == DoorReceiptState::Staged);
    receipt.limit(base + 30);
    receipt.observe(feedback, base + 30, 5);
    assert(receipt.status().state == DoorReceiptState::Expired);
    receipt.begin(9, DoorCommand::Stop, base + 30, expires, 5);
    receipt.stage(false);
    feedback.garage.last_state_us = feedback.garage.last_broadcast_us = base + 40;
    receipt.observe(feedback, base + 40, 6);
    assert(receipt.status().state == DoorReceiptState::Rejected);

    receipt.begin(10, DoorCommand::Stop, base + 39, expires, 5);
    receipt.observe(feedback, base + 40, 6);
    assert(receipt.status().state == DoorReceiptState::TargetObserved);
    receipt.begin(11, DoorCommand::Open, base + 40, expires, 6);
    receipt.finish(DoorReceiptState::Unknown);
    receipt.observe(feedback, expires, 6);
    assert(receipt.status().state == DoorReceiptState::Unknown);
}
void reversal(bool opening, bool finish_original) {
    DoorTarget p;
    auto       s = snapshot(opening ? DoorState::Opening : DoorState::Closing, base);
    p.request(!opening, s.actuator_error, base, base + 2'000'000, 1, 7);
    auto a = p.poll(s, base, 7, true);
    assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::Stop);
    for (unsigned i = 1; i <= 50; ++i) {
        const auto now = base + i * 1000;
        p.request(!opening, s.actuator_error, now, now + 2'000'000, i + 1, 7);
        assert(p.status().expires_us == base + 2'000'000);
        assert(p.poll(s, now, 7, true).kind == DoorTarget::Kind::None);
    }
    p.pulse(0x0140, base + 50'000);
    s = snapshot(DoorState::Stopped, base + 100'000);
    assert(p.poll(s, base + 100'000, 7, true).kind == DoorTarget::Kind::None);
    p.request(opening, s.actuator_error, base + 900'000, base + 2'900'000, 60, 7);
    if (!finish_original)
        p.request(!opening, s.actuator_error, base + 1'050'000, base + 3'050'000, 61, 7);
    assert(p.poll(s, base + 1'099'999, 7, true).kind == DoorTarget::Kind::None);
    const auto due = base + (finish_original ? 1'200'000 : 1'350'000);
    assert(p.poll(s, due - 1, 7, true).kind == DoorTarget::Kind::None);
    a                 = p.poll(s, due, 7, true);
    const bool target = finish_original ? opening : !opening;
    assert(a.kind == DoorTarget::Kind::Send);
    assert(a.command == (target ? DoorCommand::OpenTarget : DoorCommand::CloseTarget));
    assert(p.poll(s, due + 1, 7, true).kind == DoorTarget::Kind::None); // Never resend.
    p.pulse(target ? 0x0110 : 0x0120, due + 10);
    s = snapshot(target ? DoorState::Opening : DoorState::Closing, due + 1000);
    assert(p.poll(s, due + 1000, 7, true).kind == DoorTarget::Kind::Settled);
    assert(!p.status().pending);
    assert(p.poll(s, due + 2000, 7, true).kind == DoorTarget::Kind::None);
}
void cancellation() {
    for (unsigned failure = 0; failure < 7; ++failure) {
        DoorTarget p;
        auto       s = snapshot(DoorState::Opening, base);
        p.request(false, s.actuator_error, base, base + 2'000'000, 1, 7);
        assert(p.poll(s, base, 7, true).command == DoorCommand::Stop);
        p.pulse(0x0140, base + 50'000);
        s = snapshot(DoorState::Stopped, base + 100'000);
        p.poll(s, base + 100'000, 7, true);
        auto now = base + 200'000;
        if (failure == 0) s.actuator_error = true;
        if (failure == 1) s.actuator_error_valid = false;
        if (failure == 2) now = base + 2'000'000;
        if (failure == 3) now = base - 1;
        if (failure == 4) s = snapshot(DoorState::Opening, now);
        const auto a = p.poll(s, now, failure == 5 ? 8 : 7, failure != 6);
        assert(a.kind == DoorTarget::Kind::Cancel && !p.status().pending);
        s = snapshot(DoorState::Stopped, base + 3'000'000);
        assert(p.poll(s, base + 3'000'000, 7, true).kind == DoorTarget::Kind::None);
    }
    DoorTarget p;
    auto       s = snapshot(DoorState::Opening, base);
    p.request(false, s.actuator_error, base, base + 2'000'000, 1, 7);
    p.poll(s, base, 7, true);
    s = snapshot(DoorState::Stopped, base + 100'000); // No own stop pulse: local button won.
    assert(p.poll(s, base + 100'000, 7, true).kind == DoorTarget::Kind::Cancel);
    p.request(false, s.actuator_error, base + 200'000, base + 2'200'000, 2, 7);
    p.interrupt(3);
    assert(!p.status().pending &&
           p.poll(s, base + 600'000, 7, true).kind == DoorTarget::Kind::None);
}
void pending_direction() {
    DoorTarget p;
    auto       s = snapshot(DoorState::Closed, base);
    p.request(true, s.actuator_error, base, base + 2'000'000, 1, 7);
    assert(p.poll(s, base + 299'999, 7, true).kind == DoorTarget::Kind::None);
    assert(p.poll(s, base + 300'000, 7, true).command == DoorCommand::OpenTarget);
    p.request(false, s.actuator_error, base + 310'000, base + 2'310'000, 2, 7);
    assert(p.poll(s, base + 310'000, 7, true).command == DoorCommand::Stop);
    s = snapshot(DoorState::Closed,
                 base + 320'000); // Resting stop cancels unsent direction without a pulse.
    p.poll(s, base + 320'000, 7, true);
    assert(p.poll(s, base + 1'319'999, 7, true).kind == DoorTarget::Kind::None);
    assert(p.poll(s, base + 1'320'000, 7, true).kind == DoorTarget::Kind::Settled);
}
void core_continuation() {
    GarageCommands c;
    auto           s = snapshot(DoorState::Opening, base);
    assert(c.submit(DoorCommand::Stop, s, base, base + 2'000'000));
    assert(c.take(s, base + 10'000).reg2 == 0x0140);
    s = snapshot(DoorState::Stopped, base + 100'000);
    c.observe(s, base + 100'000);
    assert(!c.submit(DoorCommand::Close, s, base + 1'100'000, base + 2'000'000));
    assert(c.submit(DoorCommand::CloseTarget, s, base + 1'100'000, base + 2'000'000));
    assert(c.take(s, base + 1'100'000).reg2 == 0x0120);
    assert(c.take(s, base + 1'200'000).reg2 == 0);
    // A new fault cancels both forms; a parent predating it cannot continue.
    c.drive_fault(base + 1'300'000);
    s = snapshot(DoorState::Stopped, base + 1'300'000, true);
    assert(!c.submit(DoorCommand::OpenTarget, s, base + 1'400'000, base + 2'000'000));
    assert(c.submit(DoorCommand::OpenTarget, s, base + 1'400'000, base + 3'400'000));
    assert(c.take(s, base + 1'400'000).reg2 == 0);
    s = snapshot(DoorState::Stopped, base + 2'400'000, true);
    assert(c.take(s, base + 2'400'000).reg2 == 0x0110);
}
void endpoint_and_fault_return() {
    DoorTarget p;
    auto       s = snapshot(DoorState::Opening, base);
    p.request(false, false, base, base + 2'000'000, 1, 7);
    assert(p.poll(s, base, 7, true).command == DoorCommand::Stop);
    s = snapshot(DoorState::Open, base + 100'000); // Fully open before Stop could be emitted.
    p.poll(s, base + 100'000, 7, true);
    assert(p.poll(s, base + 1'100'000, 7, true).command == DoorCommand::CloseTarget);
    GarageCommands c;
    s = snapshot(DoorState::Opening, base);
    assert(c.submit(DoorCommand::Stop, s, base, base + 2'000'000));
    assert(c.take(s, base + 10'000).reg2 == 0x0140);
    c.drive_fault(base + 100'000);
    s = snapshot(DoorState::Closing, base + 100'000, true); // Drive-managed fault return.
    c.observe(s, base + 100'000);
    assert(c.submit(DoorCommand::Stop, s, base + 200'000, base + 2'200'000));
    assert(c.take(s, base + 200'000).reg2 == 0); // Stop lock still applies.
    s = snapshot(DoorState::Closing, base + 700'000, true);
    c.observe(s, base + 700'000);
    assert(c.take(s, base + 700'000).reg2 == 0x0140); // A NEW Stop must not be swallowed.
    assert(c.take(s, base + 800'000).reg2 == 0);
}
void dispatch_races() {
    DoorTarget p;
    auto       s = snapshot(DoorState::Closed, base);
    p.request(true, false, base, base + 2'000'000, 1, 7);
    assert(p.poll(s, base + 300'000, 7, true).command == DoorCommand::OpenTarget);
    p.request(false, false, base + 310'000, base + 2'310'000, 2, 7);
    assert(p.poll(s, base + 310'000, 7, true).command == DoorCommand::Stop);
    p.pulse(0x0110, base + 311'000); // Old direction was already in flight.
    s = snapshot(DoorState::Closed, base + 312'000);
    assert(p.poll(s, base + 312'000, 7, true).kind == DoorTarget::Kind::None);
    assert(p.phase() == DoorTarget::Phase::StopQueued); // Repeated starting endpoint is not rest.
    s = snapshot(DoorState::Opening, base + 400'000);
    assert(p.poll(s, base + 400'000, 7, true).kind == DoorTarget::Kind::None);
    assert(p.phase() == DoorTarget::Phase::StopQueued);
    p.pulse(0x0140, base + 850'000);
    s = snapshot(DoorState::Stopped, base + 860'000);
    p.poll(s, base + 860'000, 7, true);
    assert(p.poll(s, base + 1'859'999, 7, true).kind == DoorTarget::Kind::None);
    assert(p.poll(s, base + 1'860'000, 7, true).command == DoorCommand::CloseTarget);
    // A low-level safety stop during a direction dispatch aborts the plan.
    // It must never be turned into a second stop/retry cycle.
    p.pulse(0x0140, base + 1'870'000);
    assert(!p.status().pending);
    assert(p.poll(s, base + 1'880'000, 7, true).kind == DoorTarget::Kind::None);
}
void expired_plan_preserves_dwell() {
    DoorTarget p;
    auto       s = snapshot(DoorState::Opening, base);
    p.request(false, false, base, base + 2'000'000, 1, 7);
    assert(p.poll(s, base, 7, true).command == DoorCommand::Stop);
    p.pulse(0x0140, base + 1'700'000);
    s = snapshot(DoorState::Stopped, base + 1'800'000);
    p.poll(s, base + 1'800'000, 7, true);
    assert(p.poll(s, base + 2'000'000, 7, true).kind == DoorTarget::Kind::Cancel);
    p.request(false, false, base + 2'100'000, base + 4'100'000, 2, 7);
    s = snapshot(DoorState::Stopped, base + 2'500'000);
    assert(p.poll(s, base + 2'500'000, 7, true).kind == DoorTarget::Kind::None);
    assert(p.poll(s, base + 2'799'999, 7, true).kind == DoorTarget::Kind::None);
    assert(p.poll(s, base + 2'800'000, 7, true).command == DoorCommand::CloseTarget);
}
} // namespace
int main() {
    command_receipt();
    for (bool direction : {false, true})
        for (bool original : {false, true}) reversal(direction, original);
    cancellation();
    pending_direction();
    core_continuation();
    expired_plan_preserves_dwell();
    endpoint_and_fault_return();
    dispatch_races();
    std::puts("Door target: confirmed stop, latest goal, fixed settling, bounded expiry, no retry "
              "and fault barriers passed");
}
