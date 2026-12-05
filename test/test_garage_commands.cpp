// SPDX-License-Identifier: MIT
#include "logic/hcp_uap1.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace supramatic;
// The HCP timeline is in microseconds, like the runtime caller.
constexpr uint64_t   ms = 1000;
std::vector<uint8_t> frame(std::initializer_list<uint8_t> data) {
    std::vector<uint8_t> f(data);
    f.resize(f.size() + 2);
    hcp::append_crc(f.data(), f.size() - 2, f.size());
    return f;
}
void feedback(hcp::Responder& r, uint16_t state, uint64_t now, uint16_t flags = 0) {
    auto    f = frame({0,
                       0x10,
                       0x9d,
                       0x31,
                       0,
                       7,
                       14,
                       0,
                       0,
                       0,
                       0,
                       static_cast<uint8_t>(state >> 8),
                       static_cast<uint8_t>(state),
                       0,
                       0,
                       0,
                       0,
                       0,
                       0,
                       static_cast<uint8_t>(flags >> 8),
                       static_cast<uint8_t>(flags)});
    uint8_t out[21]{};
    assert(r.process(f.data(), f.size(), out, sizeof(out), now) == 0);
}
uint16_t poll(hcp::Responder& r, uint64_t now, uint8_t opcode = 3, size_t capacity = 21) {
    auto    f = frame({2, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0, 2, 4, 0x10, opcode, 0, 0});
    uint8_t out[21]{};
    auto    n = r.process(f.data(), f.size(), out, capacity, now);
    if (!n) return 0;
    assert(n == 21 && hcp::crc_valid(out, n));
    return hcp::get_u16(out + 7);
}
void fault_recovery() {
    for (bool opening : {false, true}) {
        GarageCommands commands;
        GarageSnapshot s;
        auto           fresh = [&](uint64_t now) {
            s.bus_seen = s.state_valid = s.actuator_error_valid = true;
            s.last_bus_us = s.last_state_us = s.last_error_us = now;
        };
        constexpr uint64_t start = 2'000'000;
        fresh(start);
        s.state         = opening ? DoorState::Opening : DoorState::Closing;
        const auto next = opening ? DoorCommand::Close : DoorCommand::Open;
        assert(commands.submit(next, s, start)); // A stop still waiting for its poll.
        fresh(start + 100000);
        s.state          = DoorState::Stopped;
        s.actuator_error = true;
        commands.drive_fault(start + 100000);
        commands.observe(s, start + 100000);
        assert(command_feedback_valid(s, start + 100000));
        assert(!motion_feedback_valid(s, start + 100000)); // OTA/restart stays fault-free.
        assert(commands.take(s, start + 100000).reg2 == 0);
        // Neither a queued stop nor an old cross-core ticket may restart after the trip.
        assert(!commands.submit(next, s, start + 150000, start + GarageCommands::lifetime_us));
        assert(commands.take(s, start + 160000).reg2 == 0);
        // A NEW explicit direction can recover while the drive still reports the fault.
        assert(commands.submit(next, s, start + 200000));
        assert(commands.take(s, start + 900000).reg2 == 0); // Let the drive settle.
        fresh(start + 1200000);
        assert(commands.take(s, start + 1200000).reg2 == (opening ? 0x0120 : 0x0110));
        assert(commands.take(s, start + 1300000).reg2 == 0); // Exactly one pulse.
        fresh(start + 1400000);
        commands.observe(s, start + 1400000);
        assert(commands.take(s, start + 1400000).reg2 == 0); // Fault persistence cannot retry it.
        s.actuator_error_valid = false;
        assert(!commands.submit(next, s, start + 1500000));
        fresh(start + 1600000);
        s.obstruction_valid = s.obstruction_detected = true; // A real sensor is separate.
        assert(!commands.submit(DoorCommand::Close, s, start + 1600000));
        s.obstruction_valid = false;
        assert(!commands.submit(next, s, start + 1600000 + bus_max_age_us + 1));
    }
}
int main() {
    fault_recovery();
    {
        hcp::Responder lamp;
        feedback(lamp, 0x4000, 1'000'000);
        assert(lamp.submit(DoorCommand::LightOn, 1'000'000));
        assert(poll(lamp, 1'010'000) == 0x0800);
        feedback(lamp, 0x4000, 1'020'000, 0x0010); // Drive confirmed our toggle.
        feedback(lamp, 0x4000, 1'030'000, 0);      // Then a local control switched it back.
        assert(poll(lamp, 2'000'000) == 0); // No replay even if HP missed the intermediate state.
        assert(lamp.submit(DoorCommand::LightOn, 2'100'000));
        assert(poll(lamp, 2'110'000) == 0x0800); // Only a new explicit request acts again.
    }
    hcp::Responder     r;
    constexpr uint64_t t0 = 1'000'000;
    assert(!r.submit(DoorCommand::Open, t0)); // No feedback yet.
    feedback(r, 0x4000, t0);                  // Closed, at rest.
    assert(r.snapshot().raw_feedback_valid && r.snapshot().raw_register_count == 7);
    assert(r.snapshot().raw_registers[2] == 0x4000 && r.snapshot().last_broadcast_us == t0);
    assert(r.submit(DoorCommand::Open, t0));
    assert(poll(r, t0 + 10 * ms, 1) == 0);     // Unrelated opcode consumes nothing.
    assert(poll(r, t0 + 20 * ms, 3, 20) == 0); // Invalid capacity consumes nothing.
    assert(poll(r, t0 + 30 * ms) == 0x0110);
    assert(poll(r, t0 + 40 * ms) == 0); // One pulse, never replayed.
    assert(r.submit(DoorCommand::Open, t0 + 50 * ms));
    assert(poll(r, t0 + 60 * ms) == 0); // Duplicate target during the start window.

    // The incident case: "close" while the door travels. It becomes a stop, never a reversal.
    feedback(r, 0x0100, t0 + 200 * ms); // Opening.
    assert(r.submit(DoorCommand::Close, t0 + 200 * ms));
    assert(poll(r, t0 + 210 * ms) == 0); // Minimum pulse gap since the open pulse.
    assert(poll(r, t0 + 540 * ms) == 0x0140);
    assert(poll(r, t0 + 550 * ms) == 0);
    feedback(r, 0x0000, t0 + 900 * ms);  // Stopped.
    assert(poll(r, t0 + 910 * ms) == 0); // No automatic reverse after the stop.
    assert(poll(r, t0 + 1'000 * ms) == 0);

    // A new request from rest is honoured, but only after the drive had time to settle.
    assert(r.submit(DoorCommand::Close, t0 + 1'100 * ms));
    assert(poll(r, t0 + 1'200 * ms) == 0); // Reverse settle since the stop impulse.
    assert(poll(r, t0 + 1'560 * ms) == 0x0120);
    assert(poll(r, t0 + 1'600 * ms) == 0);

    // 0x0140 toggles: a second stop impulse within the lock is withheld even while moving.
    feedback(r, 0x0200, t0 + 3'000 * ms); // Closing.
    assert(r.submit(DoorCommand::Stop, t0 + 3'000 * ms));
    assert(poll(r, t0 + 3'100 * ms) == 0x0140);
    assert(r.submit(DoorCommand::Stop, t0 + 3'200 * ms));
    assert(poll(r, t0 + 3'300 * ms) == 0); // Stop lock.
    assert(poll(r, t0 + 3'800 * ms) == 0); // No second toggle in the same travel episode.
    assert(poll(r, t0 + 3'900 * ms) == 0);

    // Never impulse a door that is observed at rest, and never after the intent expired.
    feedback(r, 0x0000, t0 + 4'200 * ms);
    assert(r.submit(DoorCommand::Stop, t0 + 4'200 * ms));
    assert(poll(r, t0 + 4'400 * ms) == 0);
    assert(poll(r, t0 + 5'000 * ms) == 0);
    assert(poll(r, t0 + 6'500 * ms) == 0);

    // A start that reports movement only later still gets its stop at the fetch.
    feedback(r, 0x4000, t0 + 7'000 * ms);
    assert(r.submit(DoorCommand::Open, t0 + 7'000 * ms));
    assert(poll(r, t0 + 7'100 * ms) == 0x0110);
    assert(r.submit(DoorCommand::Stop, t0 + 7'200 * ms));
    assert(poll(r, t0 + 7'300 * ms) == 0); // Still observed at rest.
    feedback(r, 0x0100, t0 + 7'400 * ms);
    assert(poll(r, t0 + 7'900 * ms) == 0x0140);

    // Idempotent targets remain intact; a fault invalidates pre-fault intents.
    feedback(r, 0x2000, t0 + 10'000 * ms); // Open.
    assert(r.submit(DoorCommand::Open, t0 + 10'000 * ms));
    assert(poll(r, t0 + 10'100 * ms) == 0);
    feedback(r, 0x4000, t0 + 11'000 * ms, 0x1000); // Closed, actuator error.
    assert(!r.submit(DoorCommand::Open, t0 + 11'000 * ms,
                     t0 + 11'000 * ms + GarageCommands::lifetime_us));
    assert(r.submit(DoorCommand::Open, t0 + 11'010 * ms));
    assert(poll(r, t0 + 11'020 * ms) == 0); // New explicit request awaits settling.
    feedback(r, 0x4000, t0 + 12'000 * ms);
    assert(r.submit(DoorCommand::Open, t0 + 12'000 * ms));
    r.invalidate_feedback();
    feedback(r, 0x4000, t0 + 12'010 * ms);
    assert(poll(r, t0 + 12'011 * ms) == 0); // A transport fault cancels accepted intents.
    feedback(r, 0x4000, t0 + 14'000 * ms);
    assert(r.submit(DoorCommand::Open, t0 + 14'000 * ms, t0 + 14'005 * ms));
    assert(poll(r, t0 + 14'006 * ms) == 0); // Queue time cannot extend the deadline.
    assert(r.submit(DoorCommand::Close, t0 + 15'000 * ms));
    assert(poll(r, t0 + 15'100 * ms) == 0); // Already closed: idempotent.

    // The last inserted word is exposed for the bounded diagnostic trail only.
    feedback(r, 0x4000, t0 + 20'000 * ms);
    assert(r.submit(DoorCommand::Open, t0 + 20'000 * ms));
    assert(poll(r, t0 + 20'100 * ms) == 0x0110 && r.last_action() == 0x0110);
    assert(poll(r, t0 + 20'200 * ms) == 0 && r.last_action() == 0);

    // Light command testing
    feedback(r, 0x4000, t0 + 25'000 * ms);
    assert(r.submit(DoorCommand::LightOn, t0 + 25'000 * ms));
    {
        auto    f = frame({2, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0, 2, 4, 0x10, 3, 0, 0});
        uint8_t out[21]{};
        auto    n = r.process(f.data(), f.size(), out, sizeof(out), t0 + 25'100 * ms);
        assert(n == 21 && hcp::crc_valid(out, n));
        assert(hcp::get_u16(out + 7) == 0x0800);
        assert(hcp::get_u16(out + 9) == 0x0200);
        assert(r.last_action() == 0x0800);
    }
    assert(r.submit(DoorCommand::LightOn, t0 + 25'150 * ms));
    assert(poll(r, t0 + 25'180 * ms) == 0); // Duplicate target cannot replay a consumed toggle.
    feedback(r, 0x4000, t0 + 25'200 * ms, 0x0010); // Drive confirms lamp turned on.
    assert(poll(r, t0 + 25'250 * ms) == 0);        // One pulse, consumed.
    assert(r.submit(DoorCommand::LightOff, t0 + 26'000 * ms));
    {
        auto    f = frame({2, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0, 2, 4, 0x10, 3, 0, 0});
        uint8_t out[21]{};
        auto    n = r.process(f.data(), f.size(), out, sizeof(out), t0 + 26'100 * ms);
        assert(n == 21 && hcp::crc_valid(out, n));
        assert(hcp::get_u16(out + 7) == 0x0800);
        assert(hcp::get_u16(out + 9) == 0x0200);
        assert(r.last_action() == 0x0800);
    }
    assert(poll(r, t0 + 26'200 * ms) == 0);

    // Regression: a door that reaches its end position inside the start window must not turn a
    // following close into a Stop that is then dropped because the door already rests.
    feedback(r, 0x4000, t0 + 30'000 * ms); // Closed.
    assert(r.submit(DoorCommand::Open, t0 + 30'000 * ms));
    assert(poll(r, t0 + 30'010 * ms) == 0x0110);            // Start window opens.
    feedback(r, 0x2000, t0 + 30'200 * ms);                  // Open, still inside the window.
    assert(r.submit(DoorCommand::Close, t0 + 30'300 * ms)); // Stays a direction.
    assert(poll(r, t0 + 30'520 * ms) == 0x0120);            // Pulse gap, then close.
    assert(poll(r, t0 + 30'600 * ms) == 0);

    // Regression: a light intent cancelled after the controller's attribute deadline must not
    // fire later, even when the door reaches rest afterwards.
    feedback(r, 0x4000, t0 + 40'000 * ms);
    assert(r.submit(DoorCommand::LightOn, t0 + 40'000 * ms));
    r.cancel_light();
    assert(poll(r, t0 + 40'100 * ms) == 0);
    feedback(r, 0x4000, t0 + 41'000 * ms);
    assert(poll(r, t0 + 41'100 * ms) == 0);

    // Regression: consuming a motion command must not wipe a queued light intent; the light pulse
    // waits for rest and the pulse gap, then fires once.
    feedback(r, 0x4000, t0 + 50'000 * ms);
    assert(r.submit(DoorCommand::Open, t0 + 50'000 * ms));
    assert(r.submit(DoorCommand::LightOn, t0 + 50'000 * ms));
    assert(poll(r, t0 + 50'010 * ms) == 0x0110); // Motion consumed first.
    feedback(r, 0x0100, t0 + 50'200 * ms);       // Moving: light waits.
    assert(poll(r, t0 + 50'600 * ms) == 0);
    feedback(r, 0x2000, t0 + 51'000 * ms);       // Arrived at Open (rest).
    assert(poll(r, t0 + 51'100 * ms) == 0x0800); // Light fires after arrival.
    assert(poll(r, t0 + 51'200 * ms) == 0);

    // Regression: same-direction command while moving (e.g. second HomeHub echoing target state)
    // is idempotent and must NEVER convert into a Stop impulse.
    feedback(r, 0x0100, t0 + 60'000 * ms); // Opening.
    assert(r.submit(DoorCommand::Open, t0 + 60'000 * ms));
    assert(poll(r, t0 + 60'600 * ms) == 0);
    feedback(r, 0x0200, t0 + 62'000 * ms); // Closing.
    assert(r.submit(DoorCommand::Close, t0 + 62'000 * ms));
    assert(poll(r, t0 + 62'600 * ms) == 0);

    // A repeated target from another controller must not cancel an unsent Stop.
    feedback(r, 0x0100, t0 + 65'000 * ms);
    assert(r.submit(DoorCommand::Stop, t0 + 65'000 * ms));
    assert(r.submit(DoorCommand::Open, t0 + 65'001 * ms));
    assert(poll(r, t0 + 65'600 * ms) == 0x0140);
    assert(r.submit(DoorCommand::Close, t0 + 65'700 * ms));
    assert(poll(r, t0 + 66'200 * ms) == 0); // Still the same travel episode.

    // Light requests expire while the door keeps moving; reaching rest later cannot fire them.
    feedback(r, 0x0100, t0 + 67'000 * ms);
    assert(r.submit(DoorCommand::LightOn, t0 + 67'000 * ms));
    assert(poll(r, t0 + 67'500 * ms) == 0);
    feedback(r, 0x0100, t0 + 69'000 * ms);
    assert(poll(r, t0 + 70'001 * ms) == 0);
    assert(r.expired_intents() > 0);
    feedback(r, 0x2000, t0 + 70'100 * ms);
    assert(poll(r, t0 + 70'200 * ms) == 0);

    // Rest feedback clears the Stop episode even if another travel begins before the next poll.
    feedback(r, 0x0100, t0 + 71'000 * ms);
    assert(r.submit(DoorCommand::Stop, t0 + 71'000 * ms));
    assert(poll(r, t0 + 71'100 * ms) == 0x0140);
    feedback(r, 0x0000, t0 + 71'200 * ms);
    feedback(r, 0x0200, t0 + 71'700 * ms);
    assert(r.submit(DoorCommand::Stop, t0 + 71'800 * ms));
    assert(poll(r, t0 + 71'900 * ms) == 0x0140);

    // Regression: 8-register status polls writing 1 command word (write_quantity == 1) also
    // consume pending motion commands.
    feedback(r, 0x4000, t0 + 74'000 * ms);
    assert(r.submit(DoorCommand::Open, t0 + 74'000 * ms));
    {
        auto    f = frame({2, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0, 1, 2, 0xab, 3});
        uint8_t out[21]{};
        auto    n = r.process(f.data(), f.size(), out, sizeof(out), t0 + 74'600 * ms);
        assert(n == 21 && hcp::crc_valid(out, n));
        assert(hcp::get_u16(out + 7) == 0x0110);
    }

    // An opposing command that stays pending while the door starts moving externally emits
    // Stop (0x0140) on the very next poll once stop_lock_us is clear.
    feedback(r, 0x4000, t0 + 81'000 * ms);
    assert(r.submit(DoorCommand::Open, t0 + 81'000 * ms));
    // External close begins before poll can emit Open:
    feedback(r, 0x0200, t0 + 81'050 * ms);
    assert(poll(r, t0 + 81'100 * ms) == 0x0140); // Immediate stop, no wasted poll.
    // While still awaiting rest (stop_awaiting_rest_), another queued direction cannot emit 0x0140.
    assert(r.submit(DoorCommand::Open, t0 + 81'150 * ms));
    assert(poll(r, t0 + 81'700 * ms) == 0);

    std::puts("HCP commands: matching poll, one pulse, stale/fault rejection, stop-at-rest, "
              "no reversal at speed, stop lock, reverse settle, close-after-arrival and light "
              "cancellation passed");
}
