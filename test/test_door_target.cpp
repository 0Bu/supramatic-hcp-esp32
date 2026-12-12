// SPDX-License-Identifier: MIT
#include "logic/door_target.hpp"
#include "logic/door_receipt.hpp"
#include "logic/hcp_uap1.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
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
GarageSnapshot pos_snapshot(DoorState state, uint8_t pos_200, uint64_t now, bool fault = false) {
    auto s             = snapshot(state, now, fault);
    s.position_valid   = true;
    s.position_200     = pos_200;
    s.last_position_us = now;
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

    // Normal travel exceeding the 2 s start window: DirectionObserved at 0.5 s must still
    // transition to TargetObserved when the endpoint arrives at 10 s (for both Open and Close).
    for (bool open_dir : {true, false}) {
        const auto start = base + (open_dir ? 20'000'000ULL : 40'000'000ULL);
        receipt.begin(open_dir ? 12 : 13, open_dir ? DoorCommand::Open : DoorCommand::Close, start,
                      start + GarageCommands::lifetime_us, 10);
        receipt.stage(true);
        GarageObservation obs{
            snapshot(open_dir ? DoorState::Opening : DoorState::Closing, start + 500'000), true};
        obs.garage.raw_feedback_valid = true;
        obs.garage.last_broadcast_us  = start + 500'000;
        receipt.observe(obs, start + 500'000, 11);
        assert(receipt.status().state == DoorReceiptState::DirectionObserved);
        // Past the 2 s command window while still travelling: stays DirectionObserved.
        obs.garage.last_bus_us = obs.garage.last_state_us = obs.garage.last_error_us =
            obs.garage.last_broadcast_us                  = start + 5'000'000;
        receipt.observe(obs, start + 5'000'000, 12);
        assert(receipt.status().state == DoorReceiptState::DirectionObserved);
        // Endpoint arrives at 10 s: transitions to TargetObserved.
        obs.garage.state       = open_dir ? DoorState::Open : DoorState::Closed;
        obs.garage.last_bus_us = obs.garage.last_state_us = obs.garage.last_error_us =
            obs.garage.last_broadcast_us                  = start + 10'000'000;
        receipt.observe(obs, start + 10'000'000, 13);
        assert(receipt.status().state == DoorReceiptState::TargetObserved);
    }

    // Interruption during DirectionObserved transitions to Unknown so a later unrelated open
    // cannot retroactively mark TargetObserved; travel timeout past 45 s also clears to Unknown.
    {
        const auto start = base + 60'000'000ULL;
        receipt.begin(14, DoorCommand::Open, start, start + GarageCommands::lifetime_us, 20);
        receipt.stage(true);
        GarageObservation obs{snapshot(DoorState::Opening, start + 500'000), true};
        obs.garage.raw_feedback_valid = true;
        obs.garage.last_broadcast_us  = start + 500'000;
        receipt.observe(obs, start + 500'000, 21);
        assert(receipt.status().state == DoorReceiptState::DirectionObserved);
        obs.garage.state       = DoorState::Stopped;
        obs.garage.last_bus_us = obs.garage.last_state_us = obs.garage.last_error_us =
            obs.garage.last_broadcast_us                  = start + 4'000'000;
        receipt.observe(obs, start + 4'000'000, 22);
        assert(receipt.status().state == DoorReceiptState::Unknown);
        obs.garage.state       = DoorState::Open;
        obs.garage.last_bus_us = obs.garage.last_state_us = obs.garage.last_error_us =
            obs.garage.last_broadcast_us                  = start + 8'000'000;
        receipt.observe(obs, start + 8'000'000, 23);
        assert(receipt.status().state == DoorReceiptState::Unknown);

        receipt.begin(15, DoorCommand::Open, start, start + GarageCommands::lifetime_us, 30);
        receipt.stage(true);
        obs.garage.state       = DoorState::Opening;
        obs.garage.last_bus_us = obs.garage.last_state_us = obs.garage.last_error_us =
            obs.garage.last_broadcast_us                  = start + 500'000;
        receipt.observe(obs, start + 500'000, 31);
        assert(receipt.status().state == DoorReceiptState::DirectionObserved);
        const auto timed_out   = start + 500'000 + DoorReceipt::travel_timeout_us;
        obs.garage.last_bus_us = obs.garage.last_state_us = obs.garage.last_error_us =
            obs.garage.last_broadcast_us                  = timed_out;
        receipt.observe(obs, timed_out, 32);
        assert(receipt.status().state == DoorReceiptState::Unknown);
    }
}
void reversal(bool opening, bool finish_original) {
    DoorTarget p;
    auto       s = snapshot(opening ? DoorState::Opening : DoorState::Closing, base);
    p.request(!opening, s.actuator_error, base, base + 2'000'000, 1, 7, 101);
    auto a = p.poll(s, base, 7, true);
    assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::Stop);
    for (unsigned i = 1; i <= 50; ++i) {
        const auto now = base + i * 1000;
        p.request(!opening, s.actuator_error, now, now + 2'000'000, i + 1, 7, 101 + i);
        assert(p.admission_ticks() == 101);
        assert(p.status().expires_us == base + 2'000'000);
        assert(p.poll(s, now, 7, true).kind == DoorTarget::Kind::None);
    }
    p.pulse(0x0140, base + 50'000);
    s = snapshot(DoorState::Stopped, base + 100'000);
    assert(p.poll(s, base + 100'000, 7, true).kind == DoorTarget::Kind::None);
    p.request(opening, s.actuator_error, base + 900'000, base + 2'900'000, 60, 7, 1000);
    if (!finish_original)
        p.request(!opening, s.actuator_error, base + 1'050'000, base + 3'050'000, 61, 7, 2000);
    assert(p.poll(s, base + 1'099'999, 7, true).kind == DoorTarget::Kind::None);
    const auto due = base + (finish_original ? 1'200'000 : 1'350'000);
    assert(p.poll(s, due - 1, 7, true).kind == DoorTarget::Kind::None);
    a                 = p.poll(s, due, 7, true);
    const bool target = finish_original ? opening : !opening;
    assert(a.admission_ticks == (finish_original ? 1000U : 2000U));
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
    // Direct stationary endpoint arrival during non-position DirectionQueued records rest_seen_
    // so an immediate opposite request honors the full 1 s settle dwell.
    DoorTarget direct;
    s = snapshot(DoorState::Closed, base);
    direct.request(true, false, base, base + 2'000'000, 3, 7);
    assert(direct.poll(s, base + 300'000, 7, true).command == DoorCommand::OpenTarget);
    s = snapshot(DoorState::Open, base + 400'000);
    assert(direct.poll(s, base + 400'000, 7, true).kind == DoorTarget::Kind::Settled);
    direct.request(false, false, base + 450'000, base + 2'450'000, 4, 7);
    s = snapshot(DoorState::Open, base + 1'399'999);
    assert(direct.poll(s, base + 1'399'999, 7, true).kind == DoorTarget::Kind::None);
    s = snapshot(DoorState::Open, base + 1'400'000);
    assert(direct.poll(s, base + 1'400'000, 7, true).command == DoorCommand::CloseTarget);

    // Normal travel sequence (closed -> opening -> open, and symmetric open -> closing -> closed):
    // DoorTarget settles on Opening/Closing, then observes the later moving -> endpoint transition
    // while idle and enforces the full 1 s rest settle dwell before releasing the opposite
    // direction.
    for (bool open_first : {true, false}) {
        DoorTarget     normal;
        GarageCommands cmds;
        const auto     t0 = base;
        s                 = snapshot(open_first ? DoorState::Closed : DoorState::Open, t0);
        normal.request(open_first, false, t0, t0 + 2'000'000, 10, 7);
        auto a = normal.poll(s, t0 + 300'000, 7, true);
        assert(a.kind == DoorTarget::Kind::Send &&
               a.command == (open_first ? DoorCommand::OpenTarget : DoorCommand::CloseTarget));
        assert(cmds.submit(a.command, s, t0 + 300'000, a.expires));
        const auto emitted = cmds.take(s, t0 + 310'000);
        assert(emitted.reg2 == (open_first ? 0x0110 : 0x0120));
        normal.pulse(emitted.reg2, t0 + 310'000);
        // Drive reports Opening/Closing -> DoorTarget settles while motion continues.
        s = snapshot(open_first ? DoorState::Opening : DoorState::Closing, t0 + 500'000);
        cmds.observe(s, t0 + 500'000);
        assert(normal.poll(s, t0 + 500'000, 7, true).kind == DoorTarget::Kind::Settled);
        assert(!normal.status().pending);
        // 10 s later, endpoint arrives while planner is idle.
        const auto arrived = t0 + 10'000'000;
        s                  = snapshot(open_first ? DoorState::Open : DoorState::Closed, arrived);
        cmds.observe(s, arrived);
        assert(normal.poll(s, arrived, 7, true).kind == DoorTarget::Kind::None);
        // Opposite request arrives 1 ms later: must NOT fire at 301 ms or 999.999 ms.
        normal.request(!open_first, false, arrived + 1'000, arrived + 2'001'000, 11, 7);
        s = snapshot(open_first ? DoorState::Open : DoorState::Closed, arrived + 301'000);
        assert(normal.poll(s, arrived + 301'000, 7, true).kind == DoorTarget::Kind::None);
        s = snapshot(open_first ? DoorState::Open : DoorState::Closed, arrived + 999'999);
        assert(normal.poll(s, arrived + 999'999, 7, true).kind == DoorTarget::Kind::None);
        // Full 1 s settle dwell completes at arrived + 1'000'000.
        s = snapshot(open_first ? DoorState::Open : DoorState::Closed, arrived + 1'000'000);
        a = normal.poll(s, arrived + 1'000'000, 7, true);
        assert(a.kind == DoorTarget::Kind::Send &&
               a.command == (open_first ? DoorCommand::CloseTarget : DoorCommand::OpenTarget));
        assert(cmds.submit(a.command, s, arrived + 1'000'000, a.expires));
        assert(cmds.take(s, arrived + 1'000'000).reg2 == (open_first ? 0x0120 : 0x0110));
    }

    // External travel (Opening -> Open while idle) also enforces the 1 s dwell for opposite
    // requests while settling same-direction requests immediately.
    {
        DoorTarget ext;
        s = snapshot(DoorState::Opening, base);
        assert(ext.poll(s, base, 7, true).kind == DoorTarget::Kind::None);
        s = snapshot(DoorState::Open, base + 500'000);
        assert(ext.poll(s, base + 500'000, 7, true).kind == DoorTarget::Kind::None);
        ext.request(true, false, base + 510'000, base + 2'510'000, 20, 7);
        assert(ext.poll(s, base + 510'000, 7, true).kind == DoorTarget::Kind::Settled);
        ext.request(false, false, base + 520'000, base + 2'520'000, 21, 7);
        s = snapshot(DoorState::Open, base + 1'499'999);
        assert(ext.poll(s, base + 1'499'999, 7, true).kind == DoorTarget::Kind::None);
        s = snapshot(DoorState::Open, base + 1'500'000);
        assert(ext.poll(s, base + 1'500'000, 7, true).command == DoorCommand::CloseTarget);
    }

    // Direct Stop (interrupt during travel) also starts the 1 s dwell when rest arrives.
    {
        DoorTarget stopped;
        s = snapshot(DoorState::Opening, base);
        assert(stopped.poll(s, base, 7, true).kind == DoorTarget::Kind::None);
        stopped.interrupt(30);
        s = snapshot(DoorState::Stopped, base + 400'000);
        assert(stopped.poll(s, base + 400'000, 7, true).kind == DoorTarget::Kind::None);
        stopped.request(false, false, base + 410'000, base + 2'410'000, 31, 7);
        s = snapshot(DoorState::Stopped, base + 1'399'999);
        assert(stopped.poll(s, base + 1'399'999, 7, true).kind == DoorTarget::Kind::None);
        s = snapshot(DoorState::Stopped, base + 1'400'000);
        assert(stopped.poll(s, base + 1'400'000, 7, true).command == DoorCommand::CloseTarget);
    }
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
void position_open_close_and_single_pass() {
    DoorTarget p;
    auto       s = pos_snapshot(DoorState::Closed, 0, base);
    p.request_position(66, false, base, base + 2'000'000, 1, 7);
    assert(p.status().pending && p.status().has_position && p.status().target_200 == 66);
    assert(p.poll(s, base + 299'999, 7, true).kind == DoorTarget::Kind::None);
    auto a = p.poll(s, base + 300'000, 7, true);
    assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::OpenTarget);
    p.pulse(0x0110, base + 310'000);

    // Door starts opening at ~20 pos200/s -> lead clamps to max_lead_200 (5).
    s = pos_snapshot(DoorState::Opening, 4, base + 510'000);
    assert(p.poll(s, base + 510'000, 7, true).kind == DoorTarget::Kind::None);
    assert(p.phase() == DoorTarget::Phase::TrackPosition);
    for (uint8_t pos = 10; pos <= 58; pos += 4) {
        const auto now = base + 510'000 + static_cast<uint64_t>((pos - 6) / 4) * 200'000;
        s              = pos_snapshot(DoorState::Opening, pos, now);
        assert(p.poll(s, now, 7, true).kind == DoorTarget::Kind::None);
    }
    // 61 + lead(5) >= 66 -> stop pulse is issued before 66, not earlier at 58.
    const auto stop_t = base + 3'310'000;
    s                 = pos_snapshot(DoorState::Opening, 61, stop_t);
    a                 = p.poll(s, stop_t, 7, true);
    assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::Stop);
    assert(p.phase() == DoorTarget::Phase::StopAtTarget);
    p.pulse(0x0140, stop_t + 20'000);
    // Coasting slightly past 66 (e.g. 70) must settle in a single pass with no reversal.
    s = pos_snapshot(DoorState::Stopped, 70, stop_t + 250'000);
    a = p.poll(s, stop_t + 250'000, 7, true);
    assert(a.kind == DoorTarget::Kind::Settled && !p.status().pending);

    // Close from Open (200) to 66 after settling.
    const auto close_t = stop_t + 1'300'000;
    s                  = pos_snapshot(DoorState::Open, 200, close_t);
    p.request_position(66, false, close_t, close_t + 2'000'000, 2, 7);
    assert(p.poll(s, close_t + 300'000, 7, true).command == DoorCommand::CloseTarget);
    p.pulse(0x0120, close_t + 310'000);
    s = pos_snapshot(DoorState::Closing, 196, close_t + 510'000);
    assert(p.poll(s, close_t + 510'000, 7, true).kind == DoorTarget::Kind::None);
    assert(p.phase() == DoorTarget::Phase::TrackPosition);
    for (uint8_t pos = 190; pos >= 74; pos -= 4) {
        const auto now = close_t + 510'000 + static_cast<uint64_t>((194 - pos) / 4) * 200'000;
        s              = pos_snapshot(DoorState::Closing, pos, now);
        assert(p.poll(s, now, 7, true).kind == DoorTarget::Kind::None);
    }
    // 71 <= 66 + lead(5) -> stop pulse is issued before 66, not earlier at 74.
    const auto close_stop_t = close_t + 510'000 + 31ULL * 200'000;
    s                       = pos_snapshot(DoorState::Closing, 71, close_stop_t);
    a                       = p.poll(s, close_stop_t, 7, true);
    assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::Stop);
    p.pulse(0x0140, close_stop_t + 20'000);
    s = pos_snapshot(DoorState::Stopped, 65, close_stop_t + 280'000);
    assert(p.poll(s, close_stop_t + 280'000, 7, true).kind == DoorTarget::Kind::Settled);
}
void position_snap_and_deadband() {
    DoorTarget p;
    auto       s = pos_snapshot(DoorState::Stopped, 66, base);
    // <= 3% snaps to full close, >= 97% snaps to full open.
    p.request_position(6, false, base, base + 2'000'000, 1, 7);
    assert(p.status().pending && !p.status().has_position && !p.status().open);
    p.request_position(194, false, base + 10'000, base + 2'010'000, 2, 7);
    assert(p.status().pending && !p.status().has_position && p.status().open);
    p.interrupt(3);
    // Within +/-3% deadband at rest settles with no pulse.
    p.request_position(60, false, base + 100'000, base + 2'100'000, 4, 7);
    assert(p.poll(s, base + 100'000, 7, true).kind == DoorTarget::Kind::Settled);
    p.request_position(72, false, base + 200'000, base + 2'200'000, 5, 7);
    assert(p.poll(s, base + 200'000, 7, true).kind == DoorTarget::Kind::Settled);
}
void position_retarget_while_moving() {
    DoorTarget p;
    // 1. Retarget further ahead in same direction without stopping.
    auto s = pos_snapshot(DoorState::Closed, 0, base);
    p.request_position(66, false, base, base + 2'000'000, 1, 7);
    assert(p.poll(s, base + 300'000, 7, true).command == DoorCommand::OpenTarget);
    p.pulse(0x0110, base + 310'000);
    s = pos_snapshot(DoorState::Opening, 40, base + 1'000'000);
    assert(p.poll(s, base + 1'000'000, 7, true).kind == DoorTarget::Kind::None);
    assert(p.phase() == DoorTarget::Phase::TrackPosition);
    p.request_position(140, false, base + 1'100'000, base + 3'100'000, 2, 7);
    assert(p.phase() == DoorTarget::Phase::TrackPosition);
    assert(p.status().target_200 == 140);
    s = pos_snapshot(DoorState::Opening, 66, base + 1'500'000);
    assert(p.poll(s, base + 1'500'000, 7, true).kind == DoorTarget::Kind::None);
    // 2. Retarget in opposite direction stops, settles 1 s, then reverses.
    p.request_position(40, false, base + 1'600'000, base + 3'600'000, 3, 7);
    auto a = p.poll(s, base + 1'600'000, 7, true);
    assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::Stop);
    p.pulse(0x0140, base + 1'620'000);
    s = pos_snapshot(DoorState::Stopped, 74, base + 1'800'000);
    assert(p.poll(s, base + 1'800'000, 7, true).kind == DoorTarget::Kind::None);
    assert(p.poll(s, base + 2'799'999, 7, true).kind == DoorTarget::Kind::None);
    a = p.poll(s, base + 2'800'000, 7, true);
    assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::CloseTarget);
    p.pulse(0x0120, base + 2'810'000);
    // 3. Retarget within lead in same direction stops immediately.
    s = pos_snapshot(DoorState::Closing, 60, base + 3'200'000);
    assert(p.poll(s, base + 3'200'000, 7, true).kind == DoorTarget::Kind::None);
    p.request_position(58, false, base + 3'250'000, base + 5'250'000, 4, 7);
    a = p.poll(s, base + 3'250'000, 7, true);
    assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::Stop);
}
void position_faults_and_receipt() {
    // Stale position cancels with Feedback and emits zero Stop pulse.
    DoorTarget p;
    auto       s = pos_snapshot(DoorState::Opening, 20, base);
    p.request_position(120, false, base, base + 2'000'000, 1, 7);
    assert(p.poll(s, base, 7, true).kind == DoorTarget::Kind::None);
    assert(p.phase() == DoorTarget::Phase::TrackPosition);
    const auto stale_t = base + bus_max_age_us + 1;
    s.last_bus_us = s.last_state_us = s.last_error_us = stale_t; // position timestamp stays old
    auto a                                            = p.poll(s, stale_t, 7, true);
    assert(a.kind == DoorTarget::Kind::Cancel && p.reason() == DoorTarget::Reason::Feedback);

    // 45 s travel timeout expires cleanly.
    s = pos_snapshot(DoorState::Opening, 20, base);
    p.request_position(120, false, base, base + 2'000'000, 2, 7);
    assert(p.poll(s, base, 7, true).kind == DoorTarget::Kind::None);
    const auto expired_t = base + DoorTarget::position_travel_timeout_us;
    s                    = pos_snapshot(DoorState::Opening, 80, expired_t);
    a                    = p.poll(s, expired_t, 7, true);
    assert(a.kind == DoorTarget::Kind::Cancel && p.reason() == DoorTarget::Reason::Expired);

    // DoorReceipt tracks Position past 2 s using DoorControlStatus.expires_us and rejects opposite
    // pre-existing motion before direction change completes.
    DoorReceipt receipt;
    receipt.begin(12, DoorCommand::Position, base, base + GarageCommands::lifetime_us, 1);
    receipt.stage(true);
    GarageObservation obs{pos_snapshot(DoorState::Closing, 140, base + 100'000), true};
    obs.garage.raw_feedback_valid = true;
    obs.garage.last_broadcast_us  = base + 100'000;
    obs.door_control = {true, true, 12, base + DoorTarget::position_travel_timeout_us, true, 180};
    receipt.observe(obs, base + 100'000, 2);
    assert(receipt.status().state == DoorReceiptState::Staged);
    obs.garage.state             = DoorState::Opening;
    obs.garage.position_200      = 40;
    obs.garage.last_state_us     = base + 500'000;
    obs.garage.last_broadcast_us = base + 500'000;
    obs.door_control = {true, true, 12, base + DoorTarget::position_travel_timeout_us, true, 120};
    receipt.observe(obs, base + 500'000, 3);
    assert(receipt.status().state == DoorReceiptState::DirectionObserved);
    obs.garage.last_state_us = obs.garage.last_broadcast_us = base + 5'000'000;
    receipt.observe(obs, base + 5'000'000, 4);
    assert(receipt.status().state == DoorReceiptState::DirectionObserved);
    receipt.finish(DoorReceiptState::TargetObserved);
    assert(receipt.status().state == DoorReceiptState::TargetObserved);

    // GarageCommands explicitly rejects DoorCommand::Position.
    GarageCommands c;
    assert(!c.submit(DoorCommand::Position, pos_snapshot(DoorState::Closed, 0, base), base,
                     base + GarageCommands::lifetime_us));
}
void position_fault_history() {
    // At 65% and opening, a 75% target would later emit a Stop. Let the HP miss a
    // complete fault broadcast, followed by a clear before the lease ever expires.
    for (const bool seen_fault : {false, true})
        for (const bool still_in_queue : {false, true}) {
            DoorTarget               plan;
            hcp::ContinuousResponder drive;
            uint64_t                 now   = base;
            auto                     frame = [&](uint8_t position, bool fault, bool seen) {
                uint8_t bytes[23] = {0, 0x10, 0x9d, 0x31, 0, 7, 14};
                hcp::put_u16(bytes + 9, position);
                hcp::put_u16(bytes + 11, 0x0100);
                hcp::put_u16(bytes + 19, fault ? 0x1000 : 0);
                const auto length = hcp::append_crc(bytes, 21, sizeof(bytes));
                now += 20'000;
                assert(drive.process(bytes, length, nullptr, 0, now) == 0);
                const auto& s = drive.snapshot();
                if (seen) plan.observe_fault(s, drive.counters().broadcasts, s.last_broadcast_us);
            };
            auto request = [&](uint32_t revision, uint32_t sequence) {
                plan.request_position(150, false, now, now + GarageCommands::lifetime_us, revision,
                                      7, 0, sequence);
            };
            auto action = [&] { return plan.poll(drive.snapshot(), now, 7, true); };

            frame(130, false, true);
            const uint32_t admitted = plan.fault_sequence();
            if (!still_in_queue) {
                request(1, admitted);
                assert(action().kind == DoorTarget::Kind::None);
                assert(plan.phase() == DoorTarget::Phase::TrackPosition);
            }
            frame(131, true, seen_fault);
            frame(131, false, true);
            if (still_in_queue) request(1, admitted);
            assert(action().kind == DoorTarget::Kind::Cancel);
            assert(plan.reason() == DoorTarget::Reason::Feedback);
            frame(146, false, true);
            assert(action().kind == DoorTarget::Kind::None);

            // A new operator request with complete intervening observations can still
            // reach its braking point, including while its ticket waits in the HP queue.
            const uint32_t fresh = plan.fault_sequence();
            frame(147, false, true);
            frame(148, false, true);
            request(2, fresh);
            const auto stop = action();
            assert(stop.kind == DoorTarget::Kind::Send && stop.command == DoorCommand::Stop);
        }

    DoorTarget p;
    auto       s         = pos_snapshot(DoorState::Opening, 130, base, true);
    s.raw_feedback_valid = true;
    s.raw_register_count = 7;
    p.observe_fault(s, 1, base);
    const auto set         = p.fault_sequence();
    s.actuator_error_valid = false;
    s.raw_register_count   = 3;
    p.observe_fault(s, 2, base + 20'000); // A known partial report cannot clear the bit.
    s.actuator_error_valid = true;
    s.raw_register_count   = 7;
    p.observe_fault(s, 3, base + 40'000);
    assert(p.fault_sequence() == set);
    s.actuator_error = false;
    p.observe_fault(s, 5, base + 80'000); // Set -> one skipped -> clear cannot hide a new rise.
    assert(p.fault_sequence() == set);

    // Replacing an old identical plan after an observation gap must use the new
    // operator's history. A delayed duplicate from before that gap stays withdrawn.
    p.request_position(150, false, base, base + GarageCommands::lifetime_us, 3, 7, 0, set);
    assert(p.poll(s, base + 80'000, 7, true).kind == DoorTarget::Kind::None);
    p.observe_fault(s, 7, base + 120'000);
    const auto after_gap = p.fault_sequence();
    assert(after_gap != set);
    p.request_position(150, false, base + 120'000, base + 2'120'000, 4, 7, 0, after_gap);
    assert(p.poll(s, base + 120'000, 7, true).kind == DoorTarget::Kind::None);
    p.request_position(150, false, base + 100'000, base + 2'100'000, 5, 7, 0, set);
    assert(p.poll(s, base + 120'000, 7, true).kind == DoorTarget::Kind::Cancel);

    p.observe_fault(s, UINT32_MAX, base + 200'000);
    const auto saturated = p.fault_sequence();
    p.observe_fault(s, UINT32_MAX, base + 200'000); // Cached, despite HP timestamp remapping.
    assert(p.fault_sequence() == saturated);
    p.observe_fault(s, UINT32_MAX, base + 220'000);
    assert(p.fault_sequence() != saturated); // New raw time, unknown number of reports.
}
void position_fsm_edge_cases() {
    // 1. Obstruction rejects in Choose (at rest & while Closing), Settle, DirectionQueued,
    // TrackPosition.
    auto obstructed = [](DoorState state, uint8_t pos, uint64_t now) {
        auto s                 = pos_snapshot(state, pos, now);
        s.obstruction_valid    = true;
        s.obstruction_detected = true;
        return s;
    };
    {
        DoorTarget p;
        auto       s = obstructed(DoorState::Open, 200, base);
        p.request_position(100, false, base, base + 2'000'000, 1, 7);
        assert(p.poll(s, base, 7, true).kind == DoorTarget::Kind::Cancel);
        assert(p.reason() == DoorTarget::Reason::Sensor);
    }
    {
        DoorTarget p;
        auto       s = obstructed(DoorState::Closing, 150, base);
        p.request_position(100, false, base, base + 2'000'000, 2, 7);
        assert(p.poll(s, base, 7, true).kind == DoorTarget::Kind::Cancel);
        assert(p.reason() == DoorTarget::Reason::Sensor);
    }
    {
        // Obstruction detected during Settle cancels with Sensor instead of closing.
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Closed, 0, base);
        p.request_position(100, false, base, base + 2'000'000, 3, 7);
        p.poll(s, base + 300'000, 7, true);
        p.pulse(0x0110, base + 310'000);
        s = pos_snapshot(DoorState::Opening, 50, base + 1'000'000);
        p.poll(s, base + 1'000'000, 7, true);
        p.request_position(20, false, base + 1'100'000, base + 3'100'000, 4, 7);
        assert(p.poll(s, base + 1'100'000, 7, true).command == DoorCommand::Stop);
        p.pulse(0x0140, base + 1'120'000);
        s = pos_snapshot(DoorState::Stopped, 54, base + 1'200'000);
        p.poll(s, base + 1'200'000, 7, true);
        assert(p.phase() == DoorTarget::Phase::Settle);
        s = obstructed(DoorState::Stopped, 54, base + 2'200'000);
        assert(p.poll(s, base + 2'200'000, 7, true).kind == DoorTarget::Kind::Cancel);
        assert(p.reason() == DoorTarget::Reason::Sensor);
    }
    {
        // Obstruction during DirectionQueued & TrackPosition cancels with Sensor.
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Open, 200, base);
        p.request_position(100, false, base, base + 2'000'000, 5, 7);
        assert(p.poll(s, base + 300'000, 7, true).command == DoorCommand::CloseTarget);
        s = obstructed(DoorState::Open, 200, base + 400'000);
        assert(p.poll(s, base + 400'000, 7, true).kind == DoorTarget::Kind::Cancel);
        assert(p.reason() == DoorTarget::Reason::Sensor);

        p.request_position(100, false, base + 500'000, base + 2'500'000, 6, 7);
        s = pos_snapshot(DoorState::Open, 200, base + 800'000);
        assert(p.poll(s, base + 800'000, 7, true).command == DoorCommand::CloseTarget);
        p.pulse(0x0120, base + 810'000);
        s = pos_snapshot(DoorState::Closing, 190, base + 1'000'000);
        assert(p.poll(s, base + 1'000'000, 7, true).kind == DoorTarget::Kind::None);
        assert(p.phase() == DoorTarget::Phase::TrackPosition);
        s = obstructed(DoorState::Closing, 180, base + 1'200'000);
        assert(p.poll(s, base + 1'200'000, 7, true).kind == DoorTarget::Kind::Cancel);
        assert(p.reason() == DoorTarget::Reason::Sensor);
    }

    // 2. StopAtTarget deadline matches status().expires_us, expires cleanly, and interruption sets
    // stop_moving_.
    {
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Opening, 20, base);
        p.request_position(100, false, base, base + 2'000'000, 7, 7);
        assert(p.poll(s, base, 7, true).kind == DoorTarget::Kind::None);
        s      = pos_snapshot(DoorState::Opening, 98, base + 1'000'000);
        auto a = p.poll(s, base + 1'000'000, 7, true);
        assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::Stop);
        assert(p.phase() == DoorTarget::Phase::StopAtTarget);
        assert(p.status().expires_us == base + 1'000'000 + GarageCommands::lifetime_us);
        assert(p.status().expires_us == a.expires);
        // Expiration in StopAtTarget cancels cleanly.
        s = pos_snapshot(DoorState::Opening, 99, a.expires);
        assert(p.poll(s, a.expires, 7, true).kind == DoorTarget::Kind::Cancel);
        assert(p.reason() == DoorTarget::Reason::Expired);
    }
    {
        // Interrupting StopAtTarget (before 0x0140) sets stop_moving_ = true -> external rest
        // cancels.
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Opening, 20, base);
        p.request_position(100, false, base, base + 2'000'000, 8, 7);
        p.poll(s, base, 7, true);
        s = pos_snapshot(DoorState::Opening, 98, base + 100'000);
        assert(p.poll(s, base + 100'000, 7, true).command == DoorCommand::Stop);
        assert(p.phase() == DoorTarget::Phase::StopAtTarget);
        p.request_position(40, false, base + 150'000, base + 2'150'000, 9, 7);
        assert(p.phase() == DoorTarget::Phase::StopQueued);
        assert(p.status().expires_us == base + 100'000 + GarageCommands::lifetime_us);
        s = pos_snapshot(DoorState::Stopped, 99, base + 200'000);
        assert(p.poll(s, base + 200'000, 7, true).kind == DoorTarget::Kind::Cancel);
        assert(p.reason() == DoorTarget::Reason::External);
    }

    // 3. Repeated identical position_200 broadcasts while moving must not spike velocity/lead.
    {
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Closed, 0, base);
        p.request_position(12, false, base, base + 2'000'000, 10, 7);
        p.poll(s, base + 300'000, 7, true);
        p.pulse(0x0110, base + 310'000);
        // Slow door: ~4..5 pos200/s (-> lead = min_lead_200 = 2),
        // with duplicate position broadcasts in between.
        s = pos_snapshot(DoorState::Opening, 2, base + 1'000'000);
        assert(p.poll(s, base + 1'000'000, 7, true).kind == DoorTarget::Kind::None);
        s = pos_snapshot(DoorState::Opening, 2, base + 1'950'000); // unchanged position
        assert(p.poll(s, base + 1'950'000, 7, true).kind == DoorTarget::Kind::None);
        s = pos_snapshot(DoorState::Opening, 7, base + 2'000'000); // 5 units in 1000 ms, NOT 50 ms
        assert(p.poll(s, base + 2'000'000, 7, true).kind == DoorTarget::Kind::None);
        assert(p.phase() == DoorTarget::Phase::TrackPosition);
    }

    // 4. External stop, endpoint arrival, opposite direction, unexpected pulse in
    // TrackPosition/StopAtTarget, and deadband settling in Settle.
    {
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Opening, 20, base);
        p.request_position(100, false, base, base + 2'000'000, 11, 7);
        p.poll(s, base, 7, true);
        s = pos_snapshot(DoorState::Stopped, 50, base + 200'000);
        assert(p.poll(s, base + 200'000, 7, true).kind == DoorTarget::Kind::Cancel);
        assert(p.reason() == DoorTarget::Reason::External);
    }
    {
        // Reaching an endpoint (100%) while targeting an intermediate position (50%)
        // misses the target and cancels without issuing corrective motion.
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Opening, 20, base + 300'000);
        p.request_position(100, false, base + 300'000, base + 2'300'000, 12, 7);
        p.poll(s, base + 300'000, 7, true);
        s      = pos_snapshot(DoorState::Open, 200, base + 400'000);
        auto a = p.poll(s, base + 400'000, 7, true);
        assert(a.kind == DoorTarget::Kind::Cancel && a.command == DoorCommand::None);
        assert(p.reason() == DoorTarget::Reason::TargetMissed && !p.status().pending);
        assert(std::strcmp(DoorTarget::reason_name(static_cast<unsigned>(p.reason())),
                           "target_missed") == 0);
    }
    {
        // Reaching an endpoint during DirectionQueued for an intermediate target waits for a
        // fresh position sample, cancels with TargetMissed, and records rest_seen_ so any
        // follow-up request respects the full 1 s physical settle dwell.
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Closed, 0, base + 410'000);
        p.request_position(100, false, base + 410'000, base + 2'410'000, 21, 7);
        assert(p.poll(s, base + 710'000, 7, true).command == DoorCommand::OpenTarget);
        assert(p.phase() == DoorTarget::Phase::DirectionQueued);
        // Endpoint state arrives before endpoint position updates (even if position is newer than
        // direction_requested_): must wait rather than falsely settling on a mid-travel sample.
        s                  = pos_snapshot(DoorState::Open, 100, base + 790'000);
        s.last_position_us = base + 750'000;
        assert(p.poll(s, base + 790'000, 7, true).kind == DoorTarget::Kind::None);
        assert(p.phase() == DoorTarget::Phase::DirectionQueued);
        s      = pos_snapshot(DoorState::Open, 200, base + 800'000);
        auto a = p.poll(s, base + 800'000, 7, true);
        assert(a.kind == DoorTarget::Kind::Cancel && a.command == DoorCommand::None);
        assert(p.reason() == DoorTarget::Reason::TargetMissed && !p.status().pending);
        // Follow-up request past the 300 ms debounce still waits for the 1 s settle dwell from
        // rest_seen_ (base + 800'000).
        p.request_position(100, false, base + 850'000, base + 2'850'000, 28, 7);
        s = pos_snapshot(DoorState::Open, 200, base + 1'799'999);
        assert(p.poll(s, base + 1'799'999, 7, true).kind == DoorTarget::Kind::None);
        s = pos_snapshot(DoorState::Open, 200, base + 1'800'000);
        assert(p.poll(s, base + 1'800'000, 7, true).command == DoorCommand::CloseTarget);

        // Endpoint arrival within deadband during DirectionQueued settles AND preserves rest dwell
        // for a follow-up opposite request.
        DoorTarget q;
        s = pos_snapshot(DoorState::Closed, 0, base + 410'000);
        q.request_position(193, false, base + 410'000, base + 2'410'000, 29, 7);
        assert(q.poll(s, base + 710'000, 7, true).command == DoorCommand::OpenTarget);
        s = pos_snapshot(DoorState::Open, 199, base + 800'000);
        assert(q.poll(s, base + 800'000, 7, true).kind == DoorTarget::Kind::Settled);
        q.request(false, false, base + 850'000, base + 2'850'000, 30, 7);
        s = pos_snapshot(DoorState::Open, 199, base + 1'799'999);
        assert(q.poll(s, base + 1'799'999, 7, true).kind == DoorTarget::Kind::None);
        s = pos_snapshot(DoorState::Open, 199, base + 1'800'000);
        assert(q.poll(s, base + 1'800'000, 7, true).command == DoorCommand::CloseTarget);
    }
    {
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Opening, 20, base + 500'000);
        p.request_position(100, false, base + 500'000, base + 2'500'000, 13, 7);
        p.poll(s, base + 500'000, 7, true);
        s = pos_snapshot(DoorState::Closing, 30, base + 600'000);
        assert(p.poll(s, base + 600'000, 7, true).kind == DoorTarget::Kind::Cancel);
        assert(p.reason() == DoorTarget::Reason::External);
    }
    {
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Opening, 20, base + 700'000);
        p.request_position(100, false, base + 700'000, base + 2'700'000, 14, 7);
        p.poll(s, base + 700'000, 7, true);
        p.pulse(0x0110, base + 750'000); // unexpected pulse in TrackPosition
        assert(!p.status().pending && p.reason() == DoorTarget::Reason::External);
    }
    {
        // StopAtTarget reaching Open (100%) for a 50% target without 0x0140 reports a miss
        // instead of Settled, preserves rest dwell, and never issues corrective motion.
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Opening, 98, base + 800'000);
        p.request_position(100, false, base + 800'000, base + 2'800'000, 15, 7);
        assert(p.poll(s, base + 800'000, 7, true).command == DoorCommand::Stop);
        s      = pos_snapshot(DoorState::Open, 200, base + 850'000);
        auto a = p.poll(s, base + 850'000, 7, true);
        assert(a.kind == DoorTarget::Kind::Cancel && a.command == DoorCommand::None);
        assert(p.reason() == DoorTarget::Reason::TargetMissed && !p.status().pending);
        // Subsequent explicit request respects the 1 s settle dwell after rest_seen_.
        p.request_position(100, false, base + 900'000, base + 2'900'000, 22, 7);
        assert(p.poll(s, base + 1'400'000, 7, true).kind == DoorTarget::Kind::None);
        assert(p.poll(s, base + 1'850'000, 7, true).command == DoorCommand::CloseTarget);
    }
    {
        // StopAtTarget after 0x0140: coasting outside deadband_200 cancels with TargetMissed
        // and issues no corrective motion; landing right on the boundary settles.
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Opening, 98, base + 800'000);
        p.request_position(100, false, base + 800'000, base + 2'800'000, 23, 7);
        assert(p.poll(s, base + 800'000, 7, true).command == DoorCommand::Stop);
        p.pulse(0x0140, base + 820'000);
        // State becomes Stopped before post-stop position refreshes: wait, do not confirm stale
        // pos.
        s                  = pos_snapshot(DoorState::Stopped, 100, base + 860'000);
        s.last_position_us = base + 810'000;
        assert(p.poll(s, base + 860'000, 7, true).kind == DoorTarget::Kind::None);
        // Post-stop position arrives outside tolerance (107 vs target 100, diff 7 > deadband 6).
        s      = pos_snapshot(DoorState::Stopped, 107, base + 900'000);
        auto a = p.poll(s, base + 900'000, 7, true);
        assert(a.kind == DoorTarget::Kind::Cancel && a.command == DoorCommand::None);
        assert(p.reason() == DoorTarget::Reason::TargetMissed && !p.status().pending);

        // Landing exactly on the tolerance boundary (106 vs target 100, diff 6 == deadband)
        // settles.
        DoorTarget q;
        s = pos_snapshot(DoorState::Opening, 98, base + 800'000);
        q.request_position(100, false, base + 800'000, base + 2'800'000, 24, 7);
        assert(q.poll(s, base + 800'000, 7, true).command == DoorCommand::Stop);
        q.pulse(0x0140, base + 820'000);
        s = pos_snapshot(DoorState::Stopped, 106, base + 900'000);
        assert(q.poll(s, base + 900'000, 7, true).kind == DoorTarget::Kind::Settled);
    }
    {
        // Unexpected 0x0110 during StopAtTarget cancels cleanly.
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Opening, 98, base + 900'000);
        p.request_position(100, false, base + 900'000, base + 2'900'000, 16, 7);
        assert(p.poll(s, base + 900'000, 7, true).command == DoorCommand::Stop);
        p.pulse(0x0110, base + 920'000);
        assert(!p.status().pending && p.reason() == DoorTarget::Reason::External);
    }
    {
        // Settle settles immediately if fresh post-stop position ended inside deadband_200,
        // and WaitRest must NOT transition to Settle on a stale pre-stop position.
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Opening, 84, base + 1'000'000);
        p.request_position(80, false, base + 1'000'000, base + 3'000'000, 17, 7);
        assert(p.poll(s, base + 1'000'000, 7, true).command == DoorCommand::Stop);
        p.pulse(0x0140, base + 1'020'000);
        // State became Stopped before position refreshed (still stale pre-stop 84 within deadband):
        // must remain in WaitRest and NOT falsely settle in Settle!
        s                  = pos_snapshot(DoorState::Stopped, 84, base + 1'080'000);
        s.last_position_us = base + 1'010'000;
        assert(p.poll(s, base + 1'080'000, 7, true).kind == DoorTarget::Kind::None);
        assert(p.phase() == DoorTarget::Phase::WaitRest);
        assert(p.poll(s, base + 1'090'000, 7, true).kind == DoorTarget::Kind::None);
        assert(p.phase() == DoorTarget::Phase::WaitRest);
        // Fresh post-stop position arrives outside deadband (coasted to 110): enters Settle,
        // waits the 1 s settle dwell, and then starts moving toward 80.
        s = pos_snapshot(DoorState::Stopped, 110, base + 1'100'000);
        assert(p.poll(s, base + 1'100'000, 7, true).kind == DoorTarget::Kind::None);
        assert(p.phase() == DoorTarget::Phase::Settle);
        assert(p.poll(s, base + 1'500'000, 7, true).kind == DoorTarget::Kind::None);
        assert(p.poll(s, base + 2'100'000, 7, true).command == DoorCommand::CloseTarget);

        // Fresh post-stop position inside deadband settles in Settle.
        DoorTarget q;
        s = pos_snapshot(DoorState::Opening, 90, base + 1'000'000);
        q.request_position(80, false, base + 1'000'000, base + 3'000'000, 25, 7);
        assert(q.poll(s, base + 1'000'000, 7, true).command == DoorCommand::Stop);
        q.pulse(0x0140, base + 1'020'000);
        s = pos_snapshot(DoorState::Stopped, 84, base + 1'100'000);
        assert(q.poll(s, base + 1'100'000, 7, true).kind == DoorTarget::Kind::None);
        assert(q.poll(s, base + 1'110'000, 7, true).kind == DoorTarget::Kind::Settled);
    }
    {
        // TrackPosition hitting an endpoint waits for fresh position and preserves rest dwell.
        DoorTarget p;
        auto       s = pos_snapshot(DoorState::Opening, 180, base + 1'000'000);
        p.request_position(193, false, base + 1'000'000, base + 3'000'000, 26, 7);
        assert(p.poll(s, base + 1'000'000, 7, true).kind == DoorTarget::Kind::None);
        assert(p.phase() == DoorTarget::Phase::TrackPosition);
        // Endpoint state arrives before position updates: wait instead of failing prematurely.
        s                  = pos_snapshot(DoorState::Open, 180, base + 1'200'000);
        s.last_position_us = base + 1'100'000;
        assert(p.poll(s, base + 1'200'000, 7, true).kind == DoorTarget::Kind::None);
        // Fresh position 200 (diff 7 > deadband 6) cancels with TargetMissed and sets rest_seen_.
        s      = pos_snapshot(DoorState::Open, 200, base + 1'250'000);
        auto a = p.poll(s, base + 1'250'000, 7, true);
        assert(a.kind == DoorTarget::Kind::Cancel &&
               p.reason() == DoorTarget::Reason::TargetMissed);
        p.request_position(100, false, base + 1'300'000, base + 3'300'000, 27, 7);
        assert(p.poll(s, base + 1'800'000, 7, true).kind == DoorTarget::Kind::None);
        assert(p.poll(s, base + 2'250'000, 7, true).command == DoorCommand::CloseTarget);
    }
}
void position_zero_coast_settles() {
    // Reproduces fast travel stopping with zero overrun toward target_200 = 30 (15 %).
    DoorTarget p;
    auto       s = pos_snapshot(DoorState::Stopped, 6, base);
    p.request_position(30, false, base, base + 2'000'000, 1, 7);
    s = pos_snapshot(DoorState::Stopped, 6, base + 300'000);
    assert(p.poll(s, base + 300'000, 7, true).command == DoorCommand::OpenTarget);
    p.pulse(0x0110, base + 310'000);
    for (uint8_t pos = 10; pos <= 22; pos += 4) {
        const auto now = base + 510'000 + static_cast<uint64_t>((pos - 10) / 4) * 200'000;
        s              = pos_snapshot(DoorState::Opening, pos, now);
        assert(p.poll(s, now, 7, true).kind == DoorTarget::Kind::None);
        assert(p.phase() == DoorTarget::Phase::TrackPosition);
    }
    const auto open_stop_t = base + 1'260'000;
    s                      = pos_snapshot(DoorState::Opening, 25, open_stop_t);
    auto a                 = p.poll(s, open_stop_t, 7, true);
    assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::Stop);
    p.pulse(0x0140, open_stop_t + 20'000);
    s = pos_snapshot(DoorState::Stopped, 25, open_stop_t + 200'000);
    a = p.poll(s, open_stop_t + 200'000, 7, true);
    assert(a.kind == DoorTarget::Kind::Settled && !p.status().pending &&
           p.reason() == DoorTarget::Reason::None);
    assert(p.poll(s, open_stop_t + 400'000, 7, true).kind == DoorTarget::Kind::None);

    // Symmetric zero-coast stop while closing from 80 toward target_200 = 30.
    const auto close_t = open_stop_t + 1'500'000;
    s                  = pos_snapshot(DoorState::Stopped, 80, close_t);
    p.request_position(30, false, close_t, close_t + 2'000'000, 2, 7);
    s = pos_snapshot(DoorState::Stopped, 80, close_t + 300'000);
    assert(p.poll(s, close_t + 300'000, 7, true).command == DoorCommand::CloseTarget);
    p.pulse(0x0120, close_t + 310'000);
    for (uint8_t pos = 76; pos >= 40; pos -= 4) {
        const auto now = close_t + 510'000 + static_cast<uint64_t>((76 - pos) / 4) * 200'000;
        s              = pos_snapshot(DoorState::Closing, pos, now);
        assert(p.poll(s, now, 7, true).kind == DoorTarget::Kind::None);
        assert(p.phase() == DoorTarget::Phase::TrackPosition);
    }
    // 36 stays TrackPosition because 36 > 30 + max_lead_200 (5); 35 triggers Stop.
    const auto pre_stop_t = close_t + 510'000 + 10ULL * 200'000;
    s                     = pos_snapshot(DoorState::Closing, 36, pre_stop_t);
    assert(p.poll(s, pre_stop_t, 7, true).kind == DoorTarget::Kind::None);
    const auto close_stop_t = pre_stop_t + 50'000;
    s                       = pos_snapshot(DoorState::Closing, 35, close_stop_t);
    a                       = p.poll(s, close_stop_t, 7, true);
    assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::Stop);
    p.pulse(0x0140, close_stop_t + 20'000);
    s = pos_snapshot(DoorState::Stopped, 35, close_stop_t + 200'000);
    a = p.poll(s, close_stop_t + 200'000, 7, true);
    assert(a.kind == DoorTarget::Kind::Settled && !p.status().pending &&
           p.reason() == DoorTarget::Reason::None);
}

void closing_transient_endstop() {
    // Reversal while closing sees 0x4260 (decoded as Closing) before 0x4060 (Closed):
    // must keep WaitRest without cancelling on Feedback or starting Settle early.
    {
        DoorTarget plan;
        auto       s = pos_snapshot(DoorState::Closing, 2, base);
        plan.request(true, false, base, base + GarageCommands::lifetime_us, 1, 7);
        auto a = plan.poll(s, base, 7, true);
        assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::Stop);
        const auto stop_t = base + 20'000;
        plan.pulse(0x0140, stop_t);
        assert(plan.phase() == DoorTarget::Phase::WaitRest);

        s = pos_snapshot(decode_door_state(0x4260), 0, stop_t + 100'000);
        assert(s.state == DoorState::Closing);
        a = plan.poll(s, stop_t + 100'000, 7, true);
        assert(a.kind == DoorTarget::Kind::None && plan.phase() == DoorTarget::Phase::WaitRest);

        const auto rest_t = stop_t + 300'000;
        s                 = pos_snapshot(decode_door_state(0x4060), 0, rest_t);
        assert(s.state == DoorState::Closed);
        a = plan.poll(s, rest_t, 7, true);
        assert(a.kind == DoorTarget::Kind::None && plan.phase() == DoorTarget::Phase::Settle);
        // Settle timer runs from rest_t (0x4060), not stop_t + 100 ms (0x4260).
        assert(plan.poll(s, rest_t + DoorTarget::settle_us - 1, 7, true).kind ==
               DoorTarget::Kind::None);
        a = plan.poll(s, rest_t + DoorTarget::settle_us, 7, true);
        assert(a.kind == DoorTarget::Kind::Send && a.command == DoorCommand::OpenTarget);
    }

    // Closing plan + DoorReceipt keep tracking smoothly through 0x4260 until 0x4060 settles.
    {
        DoorTarget  plan;
        DoorReceipt receipt;
        auto        s = pos_snapshot(DoorState::Open, 200, base);
        receipt.begin(2, DoorCommand::Close, base, base + GarageCommands::lifetime_us, 1);
        plan.request(false, false, base, base + GarageCommands::lifetime_us, 2, 7);
        assert(plan.poll(s, base + 300'000, 7, true).command == DoorCommand::CloseTarget);
        receipt.stage(true);
        plan.pulse(0x0120, base + 310'000);

        GarageObservation obs{pos_snapshot(decode_door_state(0x0260), 100, base + 1'000'000), true};
        obs.garage.raw_feedback_valid = true;
        obs.garage.last_broadcast_us  = obs.garage.last_state_us;
        assert(plan.poll(obs.garage, base + 1'000'000, 7, true).kind == DoorTarget::Kind::Settled);
        receipt.observe(obs, base + 1'000'000, 2);
        assert(receipt.status().state == DoorReceiptState::DirectionObserved);

        obs.garage = pos_snapshot(decode_door_state(0x4260), 0, base + 20'000'000);
        obs.garage.raw_feedback_valid = true;
        obs.garage.last_broadcast_us  = obs.garage.last_state_us;
        receipt.observe(obs, base + 20'000'000, 3);
        assert(receipt.status().state == DoorReceiptState::DirectionObserved);

        obs.garage = pos_snapshot(decode_door_state(0x4060), 0, base + 20'200'000);
        obs.garage.raw_feedback_valid = true;
        obs.garage.last_broadcast_us  = obs.garage.last_state_us;
        receipt.observe(obs, base + 20'200'000, 4);
        assert(receipt.status().state == DoorReceiptState::TargetObserved);
    }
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
    position_open_close_and_single_pass();
    position_snap_and_deadband();
    position_retarget_while_moving();
    position_faults_and_receipt();
    position_fault_history();
    position_fsm_edge_cases();
    position_zero_coast_settles();
    closing_transient_endstop();
    std::puts("Door target: confirmed stop, latest goal, fixed settling, bounded expiry, no retry "
              "and fault barriers passed");
}
