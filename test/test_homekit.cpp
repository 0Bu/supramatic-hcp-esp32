#include "logic/homekit_mapping.hpp"
#include "logic/hcp_uap1.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>

namespace {
// Selected diagnostic snapshots from owner-operated E4 B1 tests on 2026-11-05.
// Registers are measured; the Modbus envelopes/CRCs below are reconstructed host
// input, not captured wire frames. See docs/HCP2.md.
void recorded_feedback() {
    using namespace supramatic;
    struct Sample {
        uint64_t uptime_ms;
        uint16_t registers[9];
        uint8_t  target; // 0/1 = binary goal; 2 = unavailable
    };
    constexpr Sample samples[] = {
        {4172716, {0x6000, 0xc8c8, 0x2060, 0, 0, 0, 0x0014, 1, 0}, 0},
        {4218805, {0x0300, 0x00c8, 0x0260, 0, 0, 0, 0x0014, 1, 0}, 1},
        {4239805, {0x3600, 0x0000, 0x4060, 0, 0, 0, 0x0014, 1, 0}, 1},
        {4244742, {0x7d00, 0xc800, 0x0160, 0, 0, 0, 0x0014, 1, 0}, 0},
        {4259080, {0x4f00, 0xc8c8, 0x2060, 0, 0, 0, 0x0014, 1, 0}, 0},
        {4417878, {0x6200, 0x00a2, 0x0260, 0, 0, 0x1300, 0x0014, 1, 0}, 1},
        {4418032, {0x6400, 0xa2a2, 0x0060, 0, 0, 0x1300, 0x0014, 1, 0}, 1},
        {4419410, {0x7800, 0xa2a4, 0x0060, 0, 0, 0, 0x1014, 1, 0}, 1}, // Owner: 03.
        {4564651, {0x4500, 0xc820, 0x0160, 0, 0, 0x0c00, 0x0014, 1, 0}, 0},
        {4564926, {0x4900, 0x2222, 0x0060, 0, 0, 0x0400, 0x0014, 1, 0}, 0},
        {4565432, {0x5000, 0x2222, 0x8060, 0, 0, 0, 0x1014, 1, 0}, 0}, // Owner: 05.
        {4644853, {0x5a00, 0xc822, 0x0160, 0, 0, 0, 0x0014, 1, 0}, 0},
        {4646202, {0x6d00, 0xc82c, 0x0160, 0, 0, 0x0b00, 0x0014, 1, 0}, 0},
        {4646307, {0x6f00, 0x2e2e, 0x0060, 0, 0, 0x0b00, 0x0014, 1, 0}, 0}, // Local stop.
        {4698496, {0x6a00, 0x0000, 0x4060, 0, 0, 0, 0x0014, 1, 0}, 1},
    };
    hcp::ContinuousResponder responder;
    homekit::GarageMapper    mapper;
    for (const auto& sample : samples) {
        uint8_t frame[27] = {0, 0x10, 0x9d, 0x31, 0, 9, 18};
        for (unsigned i = 0; i < 9; ++i) hcp::put_u16(frame + 7 + i * 2, sample.registers[i]);
        assert(hcp::append_crc(frame, 25, sizeof(frame)) == sizeof(frame));
        const auto now = sample.uptime_ms * 1000;
        assert(responder.process(frame, sizeof(frame), nullptr, 0, now) == 0);
        GarageObservation observation;
        observation.responder_ready = true;
        observation.published_us    = now;
        observation.garage          = responder.snapshot();
        assert(!observation.garage.obstruction_valid);
        const auto values = mapper.update(observation, now);
        assert(values.obstruction.available);
        assert(values.obstruction.value == ((sample.registers[6] & 0x3000) != 0));
        assert(values.obstruction_source == homekit::ObstructionSource::DriveFaultProxy);
        assert(values.target.available == (sample.target != 2));
        if (sample.target != 2) assert(values.target.value == sample.target);
        if (sample.registers[6] & 0x3000) {
            assert(observation.garage.actuator_error);
            assert(values.current.available && values.current.value == 4);
            GarageCommands commands;
            commands.drive_fault(now);
            assert(!commands.submit(DoorCommand::Open, observation.garage, now,
                                    now + GarageCommands::lifetime_us));
            assert(!commands.submit(DoorCommand::Close, observation.garage, now,
                                    now + GarageCommands::lifetime_us));
            const auto payload = commands.take(observation.garage, now);
            assert(payload.reg2 == 0 && payload.reg3 == 0);
            const auto next = sample.target == 0 ? DoorCommand::Close : DoorCommand::Open;
            assert(commands.submit(next, observation.garage, now + 1000));
            assert(commands.take(observation.garage, now + 1000).reg2 == 0);
            assert(commands.take(observation.garage, now + 1000000).reg2 ==
                   (next == DoorCommand::Open ? 0x0110 : 0x0120));
            assert(commands.take(observation.garage, now + 1100000).reg2 == 0);
        }
    }
}

void stopped_target_history() {
    using namespace supramatic;
    using namespace supramatic::homekit;
    GarageMapper mapper;
    uint64_t     now    = 1'000'000;
    auto         update = [&](DoorState state) {
        GarageObservation o;
        o.responder_ready = true;
        o.published_us    = now;
        auto& s           = o.garage;
        s.bus_seen = s.state_valid = s.actuator_error_valid = true;
        s.last_bus_us = s.last_state_us = s.last_error_us = now;
        s.state                                           = state;
        return mapper.update(o, now);
    };
    assert(!update(DoorState::Stopped).target.available); // Boot at an unknown partial position.
    assert(update(DoorState::Opening).target.value == 0);
    for (unsigned i = 0; i < 10; ++i) {
        now += 1'000'000;
        const auto values = update(DoorState::Stopped);
        assert(values.current.available && values.current.value == 4);
        assert(values.target.available && values.target.value == 0);
        assert(values.obstruction.available && values.obstruction.value == 0);
        assert(values.obstruction_source == ObstructionSource::DriveFaultProxy);
    }
    now += feedback_max_age_us + 1;
    assert(!update(DoorState::Stopped).target.available); // Lost continuity cannot restore history.
    assert(update(DoorState::Closing).target.value == 1);
    assert(update(DoorState::Stopped).target.value == 1);
    assert(update(DoorState::Vent).target.available);
    assert(update(DoorState::Stopped).target.value == 1);
    assert(update(DoorState::Opening).target.available);
    assert(!update(DoorState::MovingToHalf).target.available);
    assert(!update(DoorState::Stopped).target.available);
    assert(update(DoorState::Closing).target.available);
    assert(update(DoorState::HalfOpen).target.available);
    assert(update(DoorState::Stopped).target.value == 1);
    assert(update(DoorState::Opening).target.available);
    assert(!mapper.update({}, now).current.available);
    assert(!update(DoorState::Stopped).target.available);
    assert(update(DoorState::Closing).target.available);
    --now;
    assert(!update(DoorState::Stopped).target.available); // Backward clock discards history.
}

void admitted_target_lifecycle() {
    using namespace supramatic;
    using namespace supramatic::homekit;
    GarageMapper      mapper;
    GarageObservation o;
    uint64_t          now      = 1'000'000;
    auto              feedback = [&](DoorState state) {
        o.responder_ready = true;
        o.published_us    = now;
        auto& s           = o.garage;
        s.bus_seen = s.state_valid = s.actuator_error_valid = true;
        s.last_bus_us = s.last_state_us = s.last_error_us = now;
        s.state                                           = state;
        return mapper.update(o, now);
    };
    assert(feedback(DoorState::Closed).target.value == 1);
    mapper.admitted_target(0, o, now);
    assert(mapper.update(o, now).target.value == 0); // Acknowledge the admitted goal immediately.
    for (unsigned i = 0; i < 8; ++i) {
        now += 250000;
        const auto v = feedback(DoorState::Closed);
        assert(v.current.value == 1);
        assert(v.target.value == (i < 7 ? 0 : 1)); // Expiry restores feedback, never retries.
    }
    mapper.admitted_target(0, o, now);
    now += 250000;
    assert(feedback(DoorState::Opening).target.value == 0);
    mapper.admitted_target(1, o, now);
    assert(mapper.update(o, now).target.value == 1);
    now += 250000;
    auto stopped = feedback(DoorState::Stopped);
    assert(stopped.current.value == 4 && stopped.target.value == 1);
    now += 250000;
    assert(feedback(DoorState::Stopped).target.value == 1);
    mapper.admitted_target(1, o, now);
    assert(mapper.update(o, now).target.value == 1);
    now += 250000;
    assert(feedback(DoorState::Closing).target.value == 1);
    mapper.admitted_target(0, o, now);
    now += 250000;
    stopped = feedback(DoorState::Stopped);
    assert(stopped.current.value == 4 && stopped.target.value == 0);
    mapper.admitted_target(0, o, now);
    o.garage.actuator_error = true;
    assert(mapper.update(o, now).obstruction.value == 1);
    assert(mapper.update(o, now).target.value == 1); // Fault cancels presentation intent too.
    mapper.admitted_target(0, o, now); // A NEW admitted goal may recover a faulted drive.
    assert(mapper.update(o, now).target.value == 0);
    assert(mapper.update(o, now).obstruction.value == 1); // Never clear the fault optimistically.
    assert(!mapper.update({}, now).target.available);
}
} // namespace

int main() {
    using namespace supramatic;
    using namespace supramatic::homekit;
    GarageObservation o;
    assert(!garage_values(o, 0).current.available);
    o.responder_ready = true;
    o.published_us    = 1'000'000;
    auto& s           = o.garage;
    s.bus_seen        = true;
    s.last_bus_us = s.last_state_us = s.last_error_us = 1'000'000;
    s.state_valid = s.actuator_error_valid = true;
    const DoorState states[] = {DoorState::Open,    DoorState::Closed,  DoorState::Opening,
                                DoorState::Closing, DoorState::Stopped, DoorState::HalfOpen,
                                DoorState::Vent};
    for (uint8_t i = 0; i < 7; ++i) {
        s.state = states[i];
        auto v  = garage_values(o, 1'000'001);
        assert(v.current.available && v.current.value == (i < 5 ? i : 4));
        assert(v.target.available == (i < 4));
        if (i < 4) assert(v.target.value == i % 2);
        assert(v.obstruction.available && v.obstruction.value == 0);
        assert(v.obstruction_source == ObstructionSource::DriveFaultProxy);
    }
    s.state = DoorState::MovingToVent;
    assert(!garage_values(o, 1'000'001).current.available);
    s.state = DoorState::MovingToHalf;
    assert(!garage_values(o, 1'000'001).target.available);
    s.state = DoorState::Unknown;
    assert(!garage_values(o, 1'000'001).current.available);
    s.state = DoorState::Closed;
    assert(!garage_values(o, 999'999).current.available); // backwards clock
    assert(garage_values(o, 1'500'000).current.available);
    assert(garage_values(o, 1'500'001).current.reason == UnavailableReason::WorkerStale);
    o.published_us = 3'000'000;
    assert(garage_values(o, 3'000'000).current.available);
    assert(!garage_values(o, 3'000'001).current.available); // inclusive 2 s bound
    s.last_bus_us = s.last_error_us = 3'000'001;
    o.published_us                  = 3'000'001;
    assert(!garage_values(o, 3'000'001).current.available); // polls don't refresh door
    s.last_state_us = 3'000'001;
    assert(garage_values(o, 3'000'001).current.available);
    s.actuator_error = true;
    assert(garage_values(o, 3'000'001).current.available);
    assert(garage_values(o, 3'000'001).obstruction.available);
    assert(garage_values(o, 3'000'001).obstruction.value == 1);
    s.actuator_error       = false;
    s.actuator_error_valid = false;
    assert(garage_values(o, 3'000'001).target.reason == UnavailableReason::ErrorUnknown);
    s.actuator_error_valid = true;
    s.obstruction_valid    = true; // simulator only; no production HCP decoder sets this
    s.last_obstruction_us  = 3'000'001;
    for (bool detected : {false, true}) {
        s.obstruction_detected = detected;
        auto v                 = garage_values(o, 3'000'001);
        assert(v.obstruction.available && v.obstruction.value == detected);
        assert(v.obstruction_source == ObstructionSource::Sensor);
    }
    s.last_obstruction_us = 0;
    assert(!garage_values(o, 3'000'001).obstruction.available);
    s.bus_seen = false;
    assert(garage_values(o, 3'000'001).current.reason == UnavailableReason::BusStale);
    for (unsigned target = 0; target < 256; ++target)
        assert(!accepts_target(static_cast<uint8_t>(target)));
    recorded_feedback();
    stopped_target_history();
    admitted_target_lifecycle();
    {
        GarageMapper      mapper;
        GarageObservation g{};
        assert(!mapper.current_available());
        g.responder_ready = true;
        g.published_us    = 1'000'000;
        g.garage.bus_seen = g.garage.state_valid = g.garage.actuator_error_valid = true;
        g.garage.last_bus_us = g.garage.last_state_us = g.garage.last_error_us = 1'000'000;
        g.garage.state                                                         = DoorState::Closed;
        assert(mapper.update(g, 1'000'000).current.available);
        assert(mapper.current_available());
        assert(!mapper.update({}, 1'000'000).current.available);
        assert(!mapper.current_available());

        // WorkerStale grace holds only inside [bus_worker_max_age_us + 1,
        // +consumer_worker_grace_us].
        assert(!worker_stale_grace_hold(g, 1'500'000, true, true, 1'000'000));
        assert(!worker_stale_grace_hold(g, 1'500'001, false, true, 1'000'000));
        assert(worker_stale_grace_hold(g, 1'500'001, true, true, 1'000'000));
        assert(worker_stale_grace_hold(g,
                                       1'000'000 + bus_worker_max_age_us + consumer_worker_grace_us,
                                       true, true, 1'000'000));
        assert(!worker_stale_grace_hold(
            g, 1'000'000 + bus_worker_max_age_us + consumer_worker_grace_us + 1, true, true,
            1'000'000));
        g.responder_ready = false;
        assert(!worker_stale_grace_hold(g, 1'600'000, true, true, 1'000'000));
        g.responder_ready = true;
        assert(!worker_stale_grace_hold(g, 1'600'000, true, false, 1'000'000));
        g.published_us = 2'500'000;
        assert(!worker_stale_grace_hold(g, 3'000'001, true, true, 2'500'000)); // bus > 2 s
        g.garage.last_bus_us = 2'500'000;
        assert(!worker_stale_grace_hold(g, 3'000'001, true, true, 1'000'000)); // feedback > 2 s
    }
    std::puts("HomeKit mapping: fresh conservative drive-fault proxy, unknown/stale sources, "
              "recorded force trips, retained observed target and explicit fault recovery");
}
