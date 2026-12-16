// SPDX-License-Identifier: MIT
#include "ulp/mailbox.hpp"
#include "ulp/resident_view.hpp"
#include "ulp/restart.hpp"
#include "ulp/owner.hpp"
#include "ulp/calibration.hpp"
#include "ulp/startup.hpp"
#include "ulp/verification.hpp"
#include "ulp/rx_trace.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <new>
using namespace supramatic;
namespace {
constexpr uint32_t hz = 136000;
uint64_t           stamp(uint64_t us) { return ulp::us_to_ticks(us, hz); }
void feedback(hcp::ContinuousResponder& r, uint16_t state, uint16_t flags, uint64_t now,
              unsigned quantity = 7) {
    uint8_t p[27] = {
        0, 0x10, 0x9d, 0x31, 0, static_cast<uint8_t>(quantity), static_cast<uint8_t>(quantity * 2)};
    if (quantity > 2) hcp::put_u16(p + 11, state);
    if (quantity > 6) hcp::put_u16(p + 19, flags);
    const auto n = hcp::append_crc(p, 7 + quantity * 2, sizeof(p));
    assert(r.process(p, n, nullptr, 0, now) == 0);
}
template <class Core> CommandPayload poll(Core& r, uint64_t now) {
    uint8_t p[17] = {2, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0, 2, 4, 0x43, 3, 0, 0, 0, 0}, out[21];
    hcp::append_crc(p, 15, sizeof(p));
    assert(r.process(p, sizeof(p), out, sizeof(out), now) == 21);
    return {hcp::get_u16(out + 7), hcp::get_u16(out + 9)};
}
struct Fixture {
    hcp::ContinuousResponder responder;
    ulp::State               report{};
    ulp::Control             control{};
    uint32_t                 cancel_all{};
    Fixture() {
        report.control_epoch = 1;
        control.epoch        = 1;
        control.inhibit      = 0;
        feedback(responder, 0x4000, 0, 1000000);
    }
    void renew(uint64_t now) { control.lease_until_ticks = stamp(now) + stamp(ulp::lease_us); }
    bool deliver(uint64_t now) {
        // The resident engine applies cancellation generations before consuming the mailbox.
        if (control.cancel_all != cancel_all) {
            responder.cancel_commands();
            cancel_all = control.cancel_all;
        }
        return ulp::consume(control, report, responder, stamp(now), now, hz, ulp::tick_ratio(hz));
    }
    void intent(unsigned slot, DoorCommand command, uint64_t expires) {
        auto& i = control.intents[slot];
        ++i.generation;
        i.command       = static_cast<uint32_t>(command);
        i.expires_ticks = stamp(expires);
    }
};
struct AdmissionProbe {
    uint64_t expires{};
    bool     called{};
    void     cancel_commands() {}
    void     cancel_motion() {}
    bool     submit(DoorCommand, uint64_t, uint64_t deadline) {
        expires = deadline;
        called  = true;
        return true;
    }
};

void resident_deadline_compatibility() {
    // At 150 kHz Q20 rounds upward. A legacy resident needs its one-tick HP
    // adjustment; the new resident keeps that tick and corrects in microseconds.
    constexpr uint32_t rate        = 150'000;
    constexpr uint64_t start_ticks = 3ULL * rate, start_us = 3'000'000;
    const auto         ratio = ulp::tick_ratio(rate);
    for (const uint32_t capability : {2U, ulp::tick_ordered_motion}) {
        for (const uint64_t window : {GarageCommands::lifetime_us, uint64_t{200'000}}) {
            ulp::HpControlPublisher hp;
            ulp::Control            control{};
            ulp::State              report{};
            control.inhibit = 0;
            control.epoch = report.control_epoch = 1;
            hp.publish(control, start_ticks, start_us, rate, 0);
            assert(hp.stage_motion(control, DoorCommand::Stop, start_ticks, window,
                                   start_us + window, rate, {}, capability));
            const auto frame = start_ticks + 1500;
            const auto now   = ulp::fixed_ticks_to_us(frame, ratio);
            hp.publish(control, frame, start_us + 10'000, rate, 0);
            const auto nominal = start_ticks + window * rate / 1'000'000;
            const auto end     = control.intents[1].expires_ticks;
            assert(end == nominal - (capability == 2 ? 1U : 0U));
            AdmissionProbe probe;
            assert(ulp::consume(control, report, probe, frame, now, rate, ratio));
            assert(probe.called &&
                   probe.expires == now + ulp::fixed_ticks_to_us(end - frame, ratio) - 1);
            assert(probe.expires <= ulp::fixed_ticks_to_us(start_ticks, ratio) + window);
            // The independently staged lamp keeps its original time window.
            ulp::write_hp_intent(control.intents[2], DoorCommand::LightOn, end);
            probe = {};
            assert(ulp::consume(control, report, probe, frame, now, rate, ratio));
            assert(probe.called &&
                   probe.expires == now + ulp::fixed_ticks_to_us(end - frame, ratio));
        }
    }
}

void fault_ordering(uint32_t rate, uint64_t fault_tick) {
    constexpr uint64_t fault_hp = 4'000'000;
    const uint32_t     ratio    = ulp::tick_ratio(rate);
    const uint64_t     fault_lp = ulp::fixed_ticks_to_us(fault_tick, ratio);
    for (const uint32_t physical : {rate * 99 / 100, rate, rate * 101 / 100}) {
        const auto rtc = [=](uint64_t t) {
            return t < fault_hp ? fault_tick - ulp::us_to_ticks(fault_hp - t, physical)
                                : fault_tick + (t - fault_hp) * physical / 1'000'000;
        };
        for (const auto command : {DoorCommand::Stop, DoorCommand::OpenTarget}) {
            const uint16_t state   = command == DoorCommand::Stop ? 0x0100 : 0x4000;
            const uint16_t word    = command == DoorCommand::Stop ? 0x0140 : 0x0110;
            const auto     tick_us = [physical](int ticks) {
                return static_cast<int>((ticks * 1'000'000U + physical - 1) / physical);
            };
            for (const int offset :
                 {-1000, -100, -1, 0, 1, tick_us(1), tick_us(2), 100, 1000, 4900}) {
                const uint64_t admission = fault_hp + offset;
                ulp::Control   control{};
                ulp::State     report{};
                control.inhibit = 0;
                control.epoch = report.control_epoch = 1;
                ulp::HpControlPublisher  hp;
                hcp::ContinuousResponder drive;
                feedback(drive, state, 0, fault_lp - 1);
                feedback(drive, state, 0x1000, fault_lp);
                hp.publish(control, rtc(fault_hp - 10'000), fault_hp - 10'000, rate, 0);
                assert(hp.stage_motion(
                    control, command, rtc(admission), GarageCommands::lifetime_us,
                    admission + GarageCommands::lifetime_us, rate, {}, ulp::tick_ordered_motion));
                unsigned pulses = 0;
                // The worker is delayed by 20 ms while the two clocks run independently.
                // Keep the lease live until the physical Stop/reverse lock has passed.
                for (uint64_t t = fault_hp + 20'000; t < fault_hp + 1'100'000; t += 20'000) {
                    assert(!hp.publish(control, rtc(t), t, rate, report.consumed[1]).lease_expired);
                    // The frame can start before this control reaches the LP.
                    const uint64_t frame = rtc(t - 4500);
                    const uint64_t when  = ulp::fixed_ticks_to_us(frame, ratio);
                    assert(ulp::consume(control, report, drive, frame, when, rate, ratio));
                    feedback(drive, state, 0x1000, when);
                    if (const auto emitted = poll(drive, when).reg2) {
                        assert(emitted == word);
                        ++pulses;
                    }
                }
                assert(pulses == (rtc(admission) > fault_tick ? 1U : 0U));
            }
        }
    }
}

void position_feedback_origin() {
    for (const uint32_t rate : {100'000U, 136'001U, 150'000U, 200'000U}) {
        const auto         ratio  = ulp::tick_ratio(rate);
        constexpr uint64_t origin = (1ULL << 32) + 369;
        const uint64_t     anchor = origin + 2 * rate;
        const auto lp = [&](uint64_t t) { return ulp::fixed_ticks_to_us(t - origin, ratio); };
        ulp::State state{};
        state.rtc_ticks = anchor;
        state.now_us    = lp(anchor);
        GarageSnapshot sample{};
        sample.raw_feedback_valid = sample.actuator_error_valid = true;
        for (const auto raw : {anchor - rate, anchor - 1, anchor, anchor + 1, anchor + rate / 10}) {
            sample.last_error_us = sample.last_broadcast_us = lp(raw);
            assert(ulp::hp_feedback_ticks(state, sample, rate) == raw);
        }
        // A fault between the supporting position broadcast and the eventual HP staging
        // vetoes even a newly created position Stop on the LP.
        const uint64_t evidence = anchor + 1;
        sample.last_error_us = sample.last_broadcast_us = lp(evidence);
        const uint64_t submitted                        = evidence + rate / 100;
        ulp::Control   control{};
        control.inhibit = 0;
        control.epoch = state.control_epoch = 1;
        ulp::HpControlPublisher  hp;
        hcp::ContinuousResponder drive;
        feedback(drive, 0x0100, 0, lp(evidence));
        feedback(drive, 0x0100, 0x1000, lp(evidence + 1));
        constexpr uint64_t start = 10'000'000;
        assert(hp.stage_motion(control, DoorCommand::Stop,
                               ulp::hp_feedback_ticks(state, sample, rate),
                               GarageCommands::lifetime_us, start + GarageCommands::lifetime_us,
                               rate, {submitted, start}));
        hp.publish(control, submitted, start, rate, 0);
        assert(ulp::consume(control, state, drive, submitted, lp(submitted), rate, ratio));
        feedback(drive, 0x0100, 0x1000, lp(submitted) + GarageCommands::stop_lock_us);
        assert(poll(drive, lp(submitted) + GarageCommands::stop_lock_us).reg2 == 0);
        sample.actuator_error_valid = false;
        assert(ulp::hp_feedback_ticks(state, sample, rate) == 0);
    }
}

void slow_clock_expiry() {
    constexpr uint32_t rate = 150'000, physical = 148'500;
    constexpr uint64_t base = 5'000'000, end = base + GarageCommands::lifetime_us;
    const auto         rtc = [](uint64_t t) { return t * physical / 1'000'000; };
    const auto         lp  = [&](uint64_t t) {
        return ulp::fixed_ticks_to_us(rtc(t), ulp::tick_ratio(rate));
    };
    // Late first dispatch and both possible states of an earlier dispatch: the LP has
    // either consumed it into the arbiter or has not yet read its generation.
    for (const uint64_t dispatch : {base + 6000, end - 20'000}) {
        for (const bool read_before : {false, true}) {
            for (const uint64_t at : {end - 1000, end + 100}) {
                ulp::Control control{};
                ulp::State   report{};
                control.inhibit = 0;
                control.epoch = report.control_epoch = 1;
                ulp::HpControlPublisher  hp;
                hcp::ContinuousResponder drive;
                auto                     renew = [&](uint64_t t) {
                    const auto r = hp.publish(control, rtc(t), t, rate, report.consumed[1]);
                    assert(!r.lease_expired && control.cancel_all == 0);
                    assert(control.lease_until_ticks == ulp::hp_lease_until_ticks(rtc(t), rate));
                };
                auto consume = [&](uint64_t t) {
                    feedback(drive, 0x0100, 0, lp(t));
                    assert(ulp::consume(control, report, drive, rtc(t), lp(t), rate,
                                        ulp::tick_ratio(rate)));
                };
                for (uint64_t t = base; t < dispatch; t += 20'000) renew(t);
                assert(hp.stage_motion(control, DoorCommand::Stop, rtc(base),
                                       GarageCommands::lifetime_us, end, rate));
                renew(dispatch);
                if (read_before) consume(dispatch);
                if (dispatch < end - 20'000)
                    for (uint64_t t = dispatch + 20'000; t <= end - 20'000; t += 20'000) renew(t);
                ulp::write_hp_intent(control.intents[2], DoorCommand::LightOn,
                                     rtc(end + 1'000'000));
                consume(at);
                const uint16_t word = poll(drive, lp(at)).reg2;
                if (dispatch == end - 20'000 && at < end)
                    assert(word == 0x0140); // Last 20 ms still usable before the deadline.
                else
                    assert(word == 0); // No motion once withdrawn or past its native deadline.
                for (uint64_t t = at + 20'000; t <= at + 600'000; t += 20'000) {
                    renew(t);
                    consume(t);
                }
                const uint64_t rest = lp(at + 600'000);
                feedback(drive, 0x4000, 0, rest);
                assert(poll(drive, rest).reg2 == 0x0800); // Independent lamp survives retirement.
                assert(poll(drive, rest + 1).reg2 == 0);
            }
        }
    }
}

void later_position_deadline() {
    // At -1% an ordinary 90 ms lease physically spans 90.91 ms. The position
    // broadcast authorizing the Stop is 13 ms older than the HP decision; it cannot
    // be used as if it were the RTC half of the decision's paired clock reading.
    constexpr uint32_t rate = 150'000, physical = 148'500;
    constexpr uint64_t base = 5'000'000, end = base + GarageCommands::lifetime_us;
    const auto         rtc = [](uint64_t t) { return t * physical / 1'000'000; };
    const auto         lp  = [&](uint64_t t) {
        return ulp::fixed_ticks_to_us(rtc(t), ulp::tick_ratio(rate));
    };
    ulp::Control control{};
    ulp::State   report{};
    control.inhibit = 0;
    control.epoch = report.control_epoch = 1;
    ulp::HpControlPublisher  hp;
    hcp::ContinuousResponder drive;
    assert(hp.stage_motion(control, DoorCommand::Stop, rtc(base - 13'000),
                           GarageCommands::lifetime_us, end, rate, {rtc(base), base}));
    auto renew = [&](uint64_t t) {
        assert(!hp.publish(control, rtc(t), t, rate, report.consumed[1]).lease_expired);
    };
    auto consume = [&](uint64_t t) {
        feedback(drive, 0x0100, 0, lp(t));
        assert(ulp::consume(control, report, drive, rtc(t), lp(t), rate, ulp::tick_ratio(rate)));
    };
    renew(base);
    consume(base);
    assert(control.intents[1].command == static_cast<unsigned>(DoorCommand::Stop));
    for (uint64_t t = base + 20'000; t < end - 90'430; t += 20'000) renew(t);
    renew(end - 90'430);
    consume(end + 100);
    assert(poll(drive, lp(end + 100)).reg2 == 0);
}

void motion_publication() {
    constexpr uint64_t      now = 1'100'000, expires = now + GarageCommands::lifetime_us;
    Fixture                 f;
    ulp::HpControlPublisher hp;
    f.intent(0, DoorCommand::OpenTarget, 3'000'000);
    f.renew(now);
    assert(f.deliver(now) && f.report.consumed[0] == 1); // Queued on LP before its next poll.
    assert(hp.stage_motion(f.control, DoorCommand::CloseTarget, stamp(now),
                           GarageCommands::lifetime_us, expires, hz));
    assert(hp.stage_motion(f.control, DoorCommand::Stop, stamp(now), GarageCommands::lifetime_us,
                           expires, hz));
    assert(!hp.stage_motion(f.control, DoorCommand::OpenTarget, stamp(now),
                            GarageCommands::lifetime_us, expires, hz));
    hp.publish(f.control, stamp(now), now, hz, f.report.consumed[1]);
    assert(f.deliver(now));
    assert(poll(f.responder, now + 1).reg2 == 0); // Pending LP and unpublished HP goals retired.
    assert(f.report.consumed[1] == f.control.intents[1].generation);
    feedback(f.responder, 0x0100, 0, now + 6000);
    hp.publish(f.control, stamp(now + 6000), now + 6000, hz, f.report.consumed[1]);
    assert(f.deliver(now + 6000));
    assert(poll(f.responder, now + 6000).reg2 == 0x0140);
    auto generation = f.control.intents[1].generation;
    hp.publish(f.control, stamp(now + 7000), now + 7000, hz, f.report.consumed[1]);
    assert(f.control.intents[1].generation == generation);
    assert(poll(f.responder, now + 7000).reg2 == 0);

    enum class Retire { Cancel, Inhibit, Expire };
    for (const auto command : {DoorCommand::OpenTarget, DoorCommand::Stop}) {
        for (const auto retire : {Retire::Cancel, Retire::Inhibit, Retire::Expire}) {
            ulp::Control control{};
            control.inhibit = 0;
            ulp::write_hp_intent(control.intents[2], DoorCommand::LightOn, stamp(expires));
            assert(hp.stage_motion(control, command, stamp(now), GarageCommands::lifetime_us,
                                   expires, hz));
            if (retire == Retire::Cancel) hp.discard_staged_motion();
            if (retire == Retire::Inhibit) control.inhibit = 1;
            hp.publish(control, stamp(retire == Retire::Expire ? expires : now),
                       retire == Retire::Expire ? expires : now, hz, 0);
            control.inhibit = 0;
            hp.publish(control, stamp(retire == Retire::Expire ? expires + 1 : now + 6000),
                       retire == Retire::Expire ? expires + 1 : now + 6000, hz, 0);
            assert(!control.intents[0].command && !control.intents[1].command);
            assert(control.intents[2].command == static_cast<uint32_t>(DoorCommand::LightOn));
        }
    }
    Fixture stalled;
    stalled.renew(now);
    assert(hp.stage_motion(stalled.control, DoorCommand::OpenTarget, stamp(now),
                           GarageCommands::lifetime_us, expires, hz));
    assert(hp.publish(stalled.control, stamp(now), now, hz, stalled.report.consumed[1]).wait_us >
           0);
    assert(!stalled.deliver(now + 110'000) && stalled.report.inhibited);
    assert(hp.publish(stalled.control, stamp(now + 120'000), now + 120'000, hz,
                      stalled.report.consumed[1])
               .lease_expired);
    assert(stalled.deliver(now + 120'000));
    assert(poll(stalled.responder, now + 120'000).reg2 == 0);
    hp.publish(stalled.control, stamp(now + 125'000), now + 125'000, hz,
               stalled.report.consumed[1]);
    assert(!stalled.control.intents[0].generation);
}

void lease_gap_without_lp_frame() {
    constexpr uint64_t now = 2'100'000, resumed = now + 120'000;
    for (const auto command : {DoorCommand::OpenTarget, DoorCommand::Stop, DoorCommand::LightOn}) {
        for (const bool delivered : {false, true}) {
            Fixture                 f;
            ulp::HpControlPublisher hp;
            feedback(f.responder, command == DoorCommand::Stop ? 0x0100 : 0x4000, 0, now);
            auto submit = [&](uint64_t at) {
                constexpr uint64_t remaining = 1'500'000;
                if (command == DoorCommand::LightOn) {
                    ulp::write_hp_intent(f.control.intents[2], command,
                                         ulp::hp_light_expires_ticks(stamp(at), remaining, hz));
                } else {
                    assert(hp.stage_motion(f.control, command, stamp(at), remaining, at + remaining,
                                           hz));
                }
                const auto renewal = hp.publish(f.control, stamp(at), at, hz, f.report.consumed[1]);
                assert(!renewal.wait_us && !renewal.lease_expired);
            };
            f.renew(now);
            submit(now);
            if (delivered) assert(f.deliver(now)); // Already queued on LP, no matching poll yet.
            // No LP frame observes the expired lease. Both the old mailbox and the LP arbiter
            // must be retired on the first frame after the HP renews its lease.
            assert(hp.publish(f.control, stamp(resumed), resumed, hz, f.report.consumed[1])
                       .lease_expired);
            assert(f.control.cancel_all == 1);
            assert(f.deliver(resumed));
            assert(poll(f.responder, resumed).reg2 == 0);
            submit(resumed + 1000);
            assert(f.control.cancel_all == 1);
            assert(f.deliver(resumed + 1000));
            const auto word = command == DoorCommand::OpenTarget ? 0x0110
                              : command == DoorCommand::Stop     ? 0x0140
                                                                 : 0x0800;
            assert(poll(f.responder, resumed + 1000).reg2 == word);
            assert(poll(f.responder, resumed + 1001).reg2 == 0);
        }
    }

    // A fresh direction can arrive before the first LP frame has retired an unread Stop.
    for (const uint64_t ack_delay : {1000U, 15'000U}) {
        Fixture                 f;
        ulp::HpControlPublisher hp;
        f.intent(1, DoorCommand::Stop, now + GarageCommands::lifetime_us);
        hp.publish(f.control, stamp(now), now, hz, f.report.consumed[1]);
        assert(
            hp.publish(f.control, stamp(resumed), resumed, hz, f.report.consumed[1]).lease_expired);
        assert(hp.stage_motion(f.control, DoorCommand::OpenTarget, stamp(resumed), 10'000,
                               resumed + 10'000, hz));
        hp.publish(f.control, stamp(resumed), resumed, hz, f.report.consumed[1]);
        assert(!f.control.intents[0].generation);
        assert(f.deliver(resumed + ack_delay));
        assert(poll(f.responder, resumed + ack_delay).reg2 == 0);
        hp.publish(f.control, stamp(resumed + ack_delay), resumed + ack_delay, hz,
                   f.report.consumed[1]);
        assert(f.deliver(resumed + ack_delay));
        assert(poll(f.responder, resumed + ack_delay).reg2 == (ack_delay < 10'000 ? 0x0110 : 0));
        assert(poll(f.responder, resumed + ack_delay + 1).reg2 == 0);
    }
}
} // namespace
int main() {
    resident_deadline_compatibility();
    motion_publication();
    position_feedback_origin();
    slow_clock_expiry();
    later_position_deadline();
    lease_gap_without_lp_frame();
    for (const auto external_state : {uint16_t{0x4000}, uint16_t{0x0200}}) {
        Fixture f;
        f.intent(0, DoorCommand::OpenTarget, 3000000);
        f.intent(2, DoorCommand::LightOn, 4000000);
        f.renew(1000000);
        assert(f.deliver(1000000));
        feedback(f.responder, external_state, 0, 1000001);
        ulp::retire_motion(f.control);
        assert(f.control.intents[1].command == 0 && !f.control.intents[1].expires_ticks);
        f.renew(1000002);
        assert(f.deliver(1000002));
        assert(f.report.consumed[0] == f.control.intents[0].generation);
        // Cancellation must not convert the stale goal into a physical Stop.
        auto a = poll(f.responder, 1000003);
        assert(a.reg2 == (external_state == 0x4000 ? 0x0800 : 0));
        if (external_state != 0x4000) {
            feedback(f.responder, 0x4000, 0, 1600000);
            a = poll(f.responder, 1600001);
            assert(a.reg2 == 0x0800); // Independent pending lamp intent is preserved.
        }
        f.renew(1700000);
        assert(f.deliver(1700000));
        assert(poll(f.responder, 1700001).reg2 == 0);
    }
    {
        Fixture f;
        f.intent(0, DoorCommand::OpenTarget, 3000000);
        f.control.inhibit = 1;
        f.renew(1000000);
        assert(!f.deliver(1000000));
        f.control.inhibit = 0;
        assert(f.deliver(1000001));
        assert(poll(f.responder, 1000002).reg2 == 0); // Never replay an unread inhibited slot.
    }
    {
        Fixture f;
        f.intent(0, DoorCommand::OpenTarget, 3000000);
        f.renew(1000000);
        assert(f.deliver(1000000));
        assert(poll(f.responder, 1010000).reg2 == 0x0110);
        f.intent(1, DoorCommand::Stop, 3020000);
        f.deliver(1020000);
        feedback(f.responder, 0x0100, 0, 1110000);
        feedback(f.responder, 0x0100, 0, 1530000);
        f.renew(1530000);
        f.deliver(1530000);
        assert(poll(f.responder, 1530000).reg2 == 0x0140);
    }
    {
        Fixture f;
        f.intent(0, DoorCommand::OpenTarget, 3000000);
        f.renew(1000000);
        assert(f.deliver(1000000));
        assert(poll(f.responder, 1010000).reg2 == 0x0110);
        feedback(f.responder, 0x0100, 0, 1070000);
        f.intent(1, DoorCommand::Stop, 3070000);
        f.renew(1070000);
        f.deliver(1070000);
        feedback(f.responder, 0x8000, 0, 1120000);
        assert(poll(f.responder, 1130000).reg2 == 0);
        feedback(f.responder, 0x0200, 0, 1400000);
        f.renew(1530000);
        f.deliver(1530000);
        assert(poll(f.responder, 1530000).reg2 == 0); // The next travel episode owns no Stop.
    }
    {
        ulp::Control control{};
        control.intents[1].generation = UINT32_MAX;
        ulp::retire_motion(control);
        assert(control.intents[1].generation == 1 && !control.intents[1].expires_ticks);
    }
    for (unsigned slot = 0; slot < 3; ++slot)
        for (unsigned index = 0; index < 258; ++index) {
            const uint32_t command = index < 256 ? index : index == 256 ? 0x80000000U : 0xffffffffU;
            ulp::Control   control{};
            ulp::State     report{};
            control.epoch = report.control_epoch = 1;
            control.inhibit                      = 0;
            control.lease_until_ticks            = stamp(1050000);
            control.intents[slot] = {1, command, stamp(slot == 2 ? 4000000 : 3000000)};
            AdmissionProbe probe;
            assert(ulp::consume(control, report, probe, stamp(1000000), 1000000, hz,
                                ulp::tick_ratio(hz)));
            const bool valid = slot == 0
                                   ? (command == 1 || command == 2 || command == 6 || command == 7)
                               : slot == 1 ? command == 3
                                           : (command == 4 || command == 5);
            assert(probe.called ==
                   valid); // Full slot whitelist, including every out-of-range byte.
        }
    for (uint32_t bit = 200; bit <= 500; ++bit) {
        const auto limit = bit / 3;
        assert(!ulp::timing_violation(0, limit));
        assert(!ulp::timing_violation(limit - 1, limit));
        assert(ulp::timing_violation(limit, limit));
        assert(ulp::timing_violation(limit + 1, limit));
    }
    {
        // Every ADU length keeps all raw bytes intact; short frames additionally
        // preserve bounded timing in the unused RX tail, including unaligned storage.
        for (unsigned length = 0; length <= 64; ++length) {
            uint8_t guarded[66], packed[64]{};
            std::memset(guarded, 0xa5, sizeof(guarded));
            auto* rx = guarded + 1;
            for (unsigned i = 0; i < length; ++i) {
                ulp::trace_short_store(rx, i, i == 19 ? 70000 : 3500 + i * 37);
                rx[i] = static_cast<uint8_t>(i ^ 0x57);
            }
            assert(guarded[0] == 0xa5 && guarded[65] == 0xa5);
            for (unsigned i = 0; i < length; ++i) assert(rx[i] == (i ^ 0x57));
            std::memcpy(packed, rx, sizeof(packed));
            const auto count = ulp::trace_short_count(length);
            assert(count == (length > 1 && length <= 32 ? length - 1 : 0));
            for (unsigned i = 0; i < count; ++i)
                assert(ulp::trace_short_read(packed, length, count, i) ==
                       (i == 18 ? 65280 : (3500 + (i + 1) * 37) / 256 * 256));
            assert(ulp::trace_short_read(packed, length, count, count) == 0);
            assert(ulp::trace_short_read(packed, length, count + 1, 0) == 0);
        }
        assert(ulp::trace_short_read(nullptr, 64, 20, 0) == 0);
    }
    {
        static_assert(sizeof(ulp::Control) == 80 && offsetof(ulp::Control, trace_enabled) == 28);
        Fixture f;
        f.control.trace_enabled = 1;
        f.renew(1000000);
        assert(f.deliver(1000000) && !f.report.inhibited);
        f.control.trace_enabled = 0;
        f.renew(1000001);
        assert(f.deliver(1000001) && !f.report.inhibited);
    }
    {
        // The bootstrap suffix is opaque. After any accepted RTU traffic the
        // same bytes remain a CRC failure, including across main-CPU restarts.
        const uint8_t captured[] = {2,  '0', '1', '2', '3', 'A', 'B', 'C', 'D', 3,
                                    10, 1,   1,   1,   1,   1,   1,   1,   1,   0x17};
        assert(ulp::quarantine_startup(captured, sizeof(captured), 0));
        assert(!ulp::quarantine_startup(captured, sizeof(captured), ulp::rtu_started));
        assert(hcp::crc16(captured, sizeof(captured)) == 0x4ebb);
        hcp::ContinuousResponder r;
        uint8_t                  reply[21];
        std::memset(reply, 0xa5, sizeof(reply));
        assert(r.process(captured, sizeof(captured), reply, sizeof(reply), 1) == 0);
        assert(r.counters().crc_errors == 1);
        for (auto v : reply) assert(v == 0xa5);
        assert(ulp::trace_bound16(65534) == 65534);
        assert(ulp::trace_bound16(65535) == 65535);
        assert(ulp::trace_bound16(70000) == 65535);
        const uint32_t previous = 0xfffff000U;
        assert(ulp::trace_start_delta(previous + 4000, previous + 3520, 3520) == 4000);
        assert(ulp::trace_start_delta(4000, 3520, 3520) == 4000);
    }
    for (const bool cold : {false, true}) {
        for (const uint32_t size : {1U, 31U, 32U, 33U, 1615U}) {
            for (const unsigned fail_update : {0U, 1U, UINT32_MAX}) {
                uint32_t   read_words = 0, completed = 0, updates = 0, yields = 0;
                const auto error = ulp::hash_code_words(
                    size, cold,
                    [&](uint32_t at) {
                        assert(at == read_words++ && at < size);
                        return at ^ 0xa5a5a5a5U;
                    },
                    [&](const uint32_t* words, size_t bytes) {
                        assert(bytes && bytes % 4 == 0 && bytes <= (cold ? 128U : 4U));
                        for (size_t i = 0; i < bytes / 4; ++i)
                            assert(words[i] == ((completed + i) ^ 0xa5a5a5a5U));
                        return updates++ == fail_update ? -17 : 0;
                    },
                    [&] { ++yields; }, completed);
                assert(yields == updates);
                if (error) {
                    assert(error == -17 && updates == fail_update + 1 && completed < size);
                    assert(read_words > completed && read_words - completed <= (cold ? 32U : 1U));
                } else {
                    assert(read_words == size && completed == size);
                    assert(yields == (cold ? (size + 31U) / 32U : size));
                }
            }
        }
    }
    {
        // RTC_NOINIT storage is default-initialized again by C++ startup. Retained
        // bytes must survive that initialization before OTA consumes the receipt.
        alignas(ulp::CpuRetention) unsigned char retained[sizeof(ulp::CpuRetention)];
        std::memset(retained, 0xa5, sizeof(retained));
        auto* record = new (retained) ulp::CpuRetention;
        for (const auto byte : retained) assert(byte == 0xa5);
        record->~CpuRetention();
    }
    {
        uint8_t probe[] = {2, '0', '1', '2', '3', 'A', 'B', 'C', 'D', 3, 10, 1, 1, 1};
        for (unsigned n = 0; n < 10; ++n) assert(!ulp::quarantine_startup(probe, n, 0));
        assert(!ulp::quarantine_startup(nullptr, sizeof(probe), 0));
        for (unsigned n = 10; n <= sizeof(probe); ++n) {
            assert(ulp::quarantine_startup(probe, n, 0));
            assert(!ulp::quarantine_startup(probe, n, ulp::rtu_started));
        }
        for (unsigned i = 0; i <= 10; ++i) {
            probe[i] ^= 0x80;
            assert(!ulp::quarantine_startup(probe, sizeof(probe), 0));
            probe[i] ^= 0x80;
        }
        Fixture f;
        assert(f.responder.submit(DoorCommand::Open, 1000000));
        if (ulp::quarantine_startup(probe, 10, 0)) f.responder.invalidate_feedback();
        assert(!f.responder.snapshot().state_valid && !f.responder.snapshot().obstruction_valid);
        assert(poll(f.responder, 1000001).reg2 == 0);
    }
    {
        uint8_t probe[65] = {2, '0', '1', '2', '3', 'A', 'B', 'C', 'D', 3, 10};
        for (unsigned suffix = 0; suffix < 256; ++suffix) {
            std::memset(probe + 11, suffix, sizeof(probe) - 11);
            for (unsigned n = 11; n <= 64; ++n) {
                assert(ulp::quarantine_startup(probe, n, 0));
                assert(!ulp::quarantine_startup(probe, n, ulp::rtu_started));
            }
        }
        assert(!ulp::quarantine_startup(probe, sizeof(probe), 0));
        uint8_t    request[17] = {2, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0, 2, 4, 0x43, 3};
        const auto n           = hcp::append_crc(request, 15, sizeof(request));
        assert(!ulp::quarantine_startup(request, n, 0));
        request[n - 1] ^= 1;
        assert(!ulp::quarantine_startup(request, n, 0));
        // Optional startup detail cannot replace a true CRC capture. A later
        // CRC does replace startup detail even after Syslog has been disabled.
        assert(!ulp::capture_needed(0, true, false));
        assert(ulp::capture_needed(0, true, true));
        assert(ulp::capture_needed(0, false, false));
        assert(!ulp::capture_needed(ulp::capture_frozen, true, true));
        assert(!ulp::capture_needed(ulp::capture_frozen, false, true));
        assert(ulp::capture_needed(ulp::capture_frozen | ulp::capture_startup, false, false));
        assert(!ulp::capture_needed(ulp::capture_frozen | ulp::capture_startup, true, true));
    }
    {
        constexpr uint32_t slow = 160000, fast = 18600000;
        assert(ulp::calibrated_fast_hz(100, 100 + fast / 10, 9000000, 9016000, slow) == fast);
        const uint32_t before = 0xffff0000U, after = before + fast / 10;
        assert(ulp::calibrated_fast_hz(before, after, 9000000, 9016000, slow) == fast);
        assert(!ulp::calibrated_fast_hz(100, 100, 9000000, 9016000, slow));
        assert(!ulp::calibrated_fast_hz(100, 101, 9000000, 9000000, slow));
        assert(!ulp::calibrated_fast_hz(100, 101, 9000000, 8999999, slow));
        assert(!ulp::calibrated_fast_hz(100, 101, 9000000, 9016000, 99999));
        assert(!ulp::calibrated_fast_hz(100, 101, 9000000, 9016000, 200001));
        assert(!ulp::calibrated_fast_hz(100, 101, 9000000, 9000001, slow));
        assert(!ulp::calibrated_fast_hz(100, 101, 9000000, 9080001, slow));
        assert(!ulp::calibrated_fast_hz(0, 1199999, 9000000, 9016000, slow));
        assert(!ulp::calibrated_fast_hz(0, 2400001, 9000000, 9016000, slow));
    }
    {
        Fixture           f;
        GarageObservation o{f.responder.snapshot(), true, 1000000};
        o.transport.ulp               = {true, true, 7, 1, 322};
        o.transport.ulp.control_epoch = 1;
        assert(!ulp::restart_ready(o, 1000000)); // Broadcast alone is not a polled bus.
        (void)poll(f.responder, 1000000);
        o.garage                       = f.responder.snapshot();
        o.counters                     = f.responder.counters();
        o.transport.ulp.last_status_us = 1000000;
        assert(ulp::restart_ready(o, 1000000));
        assert(!ulp::restart_ready(o, 1500001));
        o.transport.ulp.rx_timing_errors = 1;
        assert(!ulp::restart_ready(o, 1000000));
        o.transport.ulp.rx_timing_errors = 0;
        o.garage.state                   = DoorState::Closing;
        assert(!ulp::restart_ready(o, 1000000));
        uint8_t             elf[32]{};
        ulp::RestartReceipt r{};
        r.magic  = 0x55525031;
        r.nonce  = 123;
        r.cookie = 7;
        r.check  = ulp::restart_check(r);
        assert(ulp::restart_valid(r, elf));
        ++r.nonce;
        assert(!ulp::restart_valid(r, elf));
        --r.nonce;
        elf[31] = 1;
        assert(!ulp::restart_valid(r, elf));
    }
    {
        bool valid = true;
        assert(ulp::mapped_time(900, 1000, 200, valid) == 100 && valid);
        assert(ulp::mapped_time(900, 1100, 200, valid) == 0 && valid);
        assert(ulp::mapped_time(900, 1101, 200, valid) == 0 && !valid);
        valid = true;
        assert(ulp::mapped_time(1001, 1000, 200, valid) == 0 && !valid);
        valid = true;
        assert(ulp::mapped_time(900, 1000, 50, valid) == 0 && !valid);
        // A report retained across a reboot cannot become fresh just by being read.
        valid = true;
        assert(ulp::mapped_time(1000000, 2000000, 500000, valid) == 0 && !valid);
        assert(ulp::mapped_time(2000000, 2000000, 500000, valid) == 0 && !valid);
    }
    uint64_t random = 0x9e3779b97f4a7c15ULL;
    for (unsigned i = 0; i < 20000; ++i) {
        random                = random * 6364136223846793005ULL + 1;
        const uint32_t rate   = 100000U + static_cast<uint32_t>(random % 100001U);
        const uint64_t origin = random & 0xffffffffffffULL;
        const uint64_t delta  = random % (3U * rate + 1U);
        const auto     ratio  = ulp::tick_ratio(rate);
        const uint64_t elapsed =
            ulp::fixed_ticks_to_us(origin + delta, ratio) - ulp::fixed_ticks_to_us(origin, ratio);
        // Compare against the exact rational duration, without rounding the
        // reference down to another integer microsecond first.
        const uint64_t measured = elapsed * rate, exact = delta * 1000000ULL;
        assert(measured >= exact ? measured - exact < 2U * rate : exact - measured < 2U * rate);
    }
    for (uint64_t v : {0ULL, 1ULL, 999999ULL, 1000000ULL, 0x100000000ULL}) {
        assert(ulp::ticks_to_us(stamp(v), hz) >= v);
        assert(ulp::ticks_to_us(stamp(v), hz) - v < 8);
    }
    {
        Fixture f;
        f.renew(1000000);
        f.intent(0, DoorCommand::Open, 3000000);
        assert(f.deliver(1000000));
        assert(poll(f.responder, 1000000).reg2 == 0x0110);
        f.renew(1010000);
        assert(f.deliver(1010000));
        assert(poll(f.responder, 1010000).reg2 == 0);
        assert(f.report.consumed[0] == 1);
    }
    {
        Fixture f;
        f.renew(1000000);
        f.intent(0, DoorCommand::Open, 3000000);
        assert(f.deliver(1000000));
        assert(!f.deliver(1100001)); // Main stopped refreshing its short lease.
        assert(poll(f.responder, 1100001).reg2 == 0);
        f.renew(1110000);
        assert(f.deliver(1110000));
        assert(poll(f.responder, 1110000).reg2 == 0); // Same consumed ticket cannot replay.
    }
    {
        Fixture f;
        f.renew(1000000);
        f.intent(0, DoorCommand::Open, 3000000);
        assert(f.deliver(1000000));
        f.control.epoch = 2;
        f.renew(1010000);
        assert(f.deliver(1010000));
        assert(poll(f.responder, 1010000).reg2 == 0); // New main epoch retires all old slots.
    }
    {
        Fixture f;
        feedback(f.responder, 0x0100, 0, 1000000);
        f.renew(1000000);
        f.intent(0, DoorCommand::Close, 3000000);
        f.intent(1, DoorCommand::Stop, 3000000);
        assert(f.deliver(1000000));
        assert(poll(f.responder, 1000000).reg2 == 0x0140);
        f.renew(1010000);
        assert(f.deliver(1010000));
        assert(poll(f.responder, 1010000).reg2 == 0);
        assert(f.report.consumed[0] == 1); // Stop retired the queued opposite goal.
    }
    for (unsigned bad = 0; bad < 6; ++bad) {
        Fixture f;
        f.renew(1000000);
        f.intent(0, DoorCommand::Open, 3000000);
        if (bad == 0) f.control.inhibit = 1;
        if (bad == 1) f.control.intents[0].expires_ticks = stamp(1000000);
        if (bad == 2) f.control.intents[0].expires_ticks = stamp(3000000) + 1;
        if (bad == 3) f.control.intents[0].command = static_cast<uint32_t>(DoorCommand::LightOn);
        if (bad == 4) feedback(f.responder, 0x4000, 0x3000, 1000000);
        if (bad == 5)
            feedback(f.responder, 0x4000, 0, 1000000, 3); // No current actuator-error feedback.
        (void)f.deliver(1000000);
        assert(poll(f.responder, 1000000).reg2 == 0);
    }
    for (bool opening : {false, true}) {
        Fixture    f;
        const auto next = opening ? DoorCommand::Close : DoorCommand::Open;
        feedback(f.responder, opening ? 0x0100 : 0x0200, 0, 1000000);
        f.intent(0, next, 3000000); // Main queued this before the fault, not yet consumed.
        feedback(f.responder, 0, 0x1000, 1100000);
        f.renew(1200000);
        assert(f.deliver(1200000));
        assert(poll(f.responder, 1200000).reg2 == 0); // Old goal cannot recover the fault.
        f.intent(0, next, 3300000);                   // A NEW request at 1.3 s.
        f.renew(1300000);
        assert(f.deliver(1300000));
        assert(poll(f.responder, 1300000).reg2 == 0); // Settle before a direction command.
        feedback(f.responder, 0, 0x1000, 2200000);
        f.renew(2200000);
        assert(f.deliver(2200000));
        assert(poll(f.responder, 2200000).reg2 == (opening ? 0x0120 : 0x0110));
        f.renew(2210000);
        assert(f.deliver(2210000));
        assert(poll(f.responder, 2210000).reg2 == 0); // Neither the ticket nor the fault retries.
        GarageObservation o;
        o.responder_ready       = true;
        o.published_us          = 2210000;
        o.garage                = f.responder.snapshot();
        o.transport.ulp.enabled = true;
        assert(!ulp::restart_ready(o, 2210000)); // Command recovery is not OTA proof.
    }
    {
        Fixture f;
        f.renew(1000000);
        f.intent(2, DoorCommand::LightOn, 4000000);
        assert(f.deliver(1000000));
        auto word = poll(f.responder, 1000000);
        assert(word.reg2 == 0x0800 && word.reg3 == 0x0200);
        f.intent(2, DoorCommand::LightOn, 4000000);
        f.renew(1010000);
        assert(f.deliver(1010000));
        assert(poll(f.responder, 1010000).reg2 ==
               0); // A duplicate user request is not a toggle retry.
        assert(!f.responder.snapshot().obstruction_valid);
    }
    for (bool opening : {false, true}) {
        Fixture f;
        feedback(f.responder, opening ? 0x0100 : 0x0200, 0, 1000000);
        f.intent(1, DoorCommand::Stop, 3000000);
        f.renew(1000000);
        assert(f.deliver(1000000));
        assert(poll(f.responder, 1000000).reg2 == 0x0140);
        feedback(f.responder, 0, 0, 1100000);
        const auto target = opening ? DoorCommand::CloseTarget : DoorCommand::OpenTarget;
        f.intent(0, target, 3000000); // Same parent deadline, not a new/retried request.
        f.renew(2100000);
        assert(f.deliver(2100000));
        assert(poll(f.responder, 2100000).reg2 == (opening ? 0x0120 : 0x0110));
        assert(poll(f.responder, 2110000).reg2 == 0);
        feedback(f.responder, 0, 0x1000, 2200000);
        f.intent(0, target, 3000000); // A fault, unlike a commanded stop, retires the parent.
        f.renew(2300000);
        assert(f.deliver(2300000));
        assert(poll(f.responder, 2300000).reg2 == 0);
        f.intent(0, target, 4300000); // Fresh explicit recovery after the fault.
        f.renew(2310000);
        assert(f.deliver(2310000));
        assert(poll(f.responder, 2310000).reg2 == 0);
        feedback(f.responder, 0, 0x1000, 3300000);
        assert(poll(f.responder, 3300000).reg2 == (opening ? 0x0120 : 0x0110));
    }
    for (const uint32_t rate : {100000U, 136000U, 136001U, 150000U, 200000U}) {
        // Vary the phase of the fault within the resident's rounded LP clock,
        // including after a long resident lifetime across main-processor restarts.
        for (const uint64_t phase : {0ULL, 1ULL, 2ULL, 123ULL, (1ULL << 42U) + 71})
            fault_ordering(rate, 10ULL * rate + phase);
        const auto     ratio   = ulp::tick_ratio(rate);
        const uint64_t lp_now  = 1000000ULL;
        const uint64_t lp_tick = ulp::us_to_ticks(lp_now, rate);
        for (const uint32_t skew : {1U, 8U, 50U}) {
            const uint64_t hp_tick = lp_tick + skew;
            // Repro 1: unbuffered 100 ms lease exceeds the ULP upper bound by `skew` ticks
            // and permanently consumes unread intents while latching inhibited=1.
            hcp::ContinuousResponder r;
            ulp::State               report{};
            ulp::Control             control{};
            report.control_epoch      = 1;
            control.epoch             = 1;
            control.inhibit           = 0;
            control.lease_until_ticks = hp_tick + ulp::us_to_ticks(ulp::lease_us, rate);
            control.intents[0]        = {1, static_cast<uint32_t>(DoorCommand::OpenTarget),
                                         hp_tick + ulp::us_to_ticks(1'000'000, rate)};
            feedback(r, 0x4000, 0, lp_now);
            assert(!ulp::consume(control, report, r, lp_tick, lp_now, rate, ratio));
            assert(report.inhibited == 1 && report.consumed[0] == 1);
            assert(poll(r, lp_now).reg2 == 0);

            // Repro 2: even with a valid lease, unbuffered full-lifetime intent deadlines
            // exceed the ULP slot cap under cross-core skew and get silently discarded.
            for (unsigned slot = 0; slot < ulp::slots; ++slot) {
                hcp::ContinuousResponder rs;
                ulp::State               rep{};
                ulp::Control             ctrl{};
                rep.control_epoch      = 1;
                ctrl.epoch             = 1;
                ctrl.inhibit           = 0;
                ctrl.lease_until_ticks = ulp::hp_lease_until_ticks(hp_tick, rate);
                const uint64_t life =
                    slot == 2 ? GarageCommands::light_lifetime_us : GarageCommands::lifetime_us;
                const DoorCommand cmd =
                    slot == 0 ? DoorCommand::OpenTarget
                              : (slot == 1 ? DoorCommand::Stop : DoorCommand::LightOn);
                ctrl.intents[slot] = {1, static_cast<uint32_t>(cmd),
                                      hp_tick + ulp::us_to_ticks(life, rate)};
                feedback(rs, slot == 1 ? 0x0100 : 0x4000, 0, lp_now);
                assert(ulp::consume(ctrl, rep, rs, lp_tick, lp_now, rate, ratio));
                assert(!rep.inhibited && rep.consumed[slot] == 1);
                assert(poll(rs, lp_now).reg2 == 0);
            }
        }
        // Fix verification: HP helpers preserve margin across skews for motion, stop, and lamp.
        for (const uint32_t skew : {0U, 1U, 8U, 100U, 400U}) {
            const uint64_t hp_tick = lp_tick + skew;
            for (unsigned slot = 0; slot < ulp::slots; ++slot) {
                hcp::ContinuousResponder rs;
                ulp::State               rep{};
                ulp::Control             ctrl{};
                rep.control_epoch      = 1;
                ctrl.epoch             = 1;
                ctrl.inhibit           = 0;
                ctrl.lease_until_ticks = ulp::hp_lease_until_ticks(hp_tick, rate);
                const uint64_t life =
                    slot == 2 ? GarageCommands::light_lifetime_us : GarageCommands::lifetime_us;
                const DoorCommand cmd =
                    slot == 0 ? DoorCommand::OpenTarget
                              : (slot == 1 ? DoorCommand::Stop : DoorCommand::LightOn);
                const uint64_t delay = ulp::us_to_ticks(ulp::hp_intent_skew_margin_us, rate);
                if (slot == 2) {
                    ulp::write_hp_intent(ctrl.intents[slot], cmd,
                                         ulp::hp_light_expires_ticks(hp_tick, life, rate));
                } else {
                    ulp::HpControlPublisher publisher;
                    assert(publisher.stage_motion(ctrl, cmd, hp_tick, life, lp_now + life, rate));
                    publisher.publish(ctrl, hp_tick, lp_now, rate, rep.consumed[1]);
                    assert(!ctrl.intents[slot].command && !ctrl.intents[slot].expires_ticks);
                    publisher.publish(ctrl, hp_tick + delay, lp_now + ulp::hp_intent_skew_margin_us,
                                      rate, rep.consumed[1]);
                }
                const uint64_t stamp = lp_tick + (slot == 2 ? 0 : delay);
                const uint64_t when  = ulp::fixed_ticks_to_us(stamp, ratio);
                feedback(rs, slot == 1 ? 0x0100 : 0x4000, 0, when);
                assert(ulp::consume(ctrl, rep, rs, stamp, when, rate, ratio));
                assert(!rep.inhibited && rep.consumed[slot] == ctrl.intents[slot].generation);
                const auto action = poll(rs, when);
                if (slot == 0) assert(action.reg2 == 0x0110);
                if (slot == 1) assert(action.reg2 == 0x0140);
                if (slot == 2) assert(action.reg2 == 0x0800 && action.reg3 == 0x0200);
            }
        }
        // HP lease still expires on time after hp_lease_us, and shorter deadlines stay exact.
        hcp::ContinuousResponder r;
        ulp::State               rep{};
        ulp::Control             ctrl{};
        rep.control_epoch      = 1;
        ctrl.epoch             = 1;
        ctrl.inhibit           = 0;
        ctrl.lease_until_ticks = ulp::hp_lease_until_ticks(lp_tick, rate);
        assert(!ulp::consume(ctrl, rep, r, lp_tick + ulp::us_to_ticks(ulp::hp_lease_us, rate),
                             lp_now + ulp::hp_lease_us, rate, ratio));
        assert(rep.inhibited == 1);
        assert(ulp::hp_light_expires_ticks(lp_tick, 1500000ULL, rate) ==
               lp_tick + ulp::us_to_ticks(1500000ULL, rate));
    }
    // HP-side bounded report clock-skew helpers (preserving the LP binary untouched):
    // 1. hp_rtc_elapsed_ticks boundary checks.
    {
        constexpr uint32_t rate        = 136000U;
        const uint64_t     margin_tick = ulp::us_to_ticks(ulp::hp_report_skew_margin_us, rate);
        uint64_t           elapsed     = 99;
        assert(ulp::hp_rtc_elapsed_ticks(1000, 1000, rate, elapsed) && elapsed == 0);
        assert(ulp::hp_rtc_elapsed_ticks(1250, 1000, rate, elapsed) && elapsed == 250);
        assert(ulp::hp_rtc_elapsed_ticks(1000 - 1, 1000, rate, elapsed) && elapsed == 0);
        assert(ulp::hp_rtc_elapsed_ticks(1000 - margin_tick, 1000, rate, elapsed) && elapsed == 0);
        elapsed = 99;
        assert(!ulp::hp_rtc_elapsed_ticks(1000 - margin_tick - 1, 1000, rate, elapsed) &&
               elapsed == 0);
        elapsed = 99;
        assert(!ulp::hp_rtc_elapsed_ticks(999, 1000, 0, elapsed) && elapsed == 0);
    }
    // 2. hp_mapped_time boundary checks.
    {
        bool valid = true;
        assert(ulp::hp_mapped_time(900, 1000, 200, valid) == 100 && valid);
        assert(ulp::hp_mapped_time(1001, 1000, 200, valid) == 200 && valid);
        assert(ulp::hp_mapped_time(1000 + ulp::hp_report_skew_margin_us, 1000, 200, valid) == 200 &&
               valid);
        assert(ulp::hp_mapped_time(1000 + ulp::hp_report_skew_margin_us + 1, 1000, 200, valid) ==
                   0 &&
               !valid);
        valid = true;
        assert(ulp::hp_mapped_time(900, 1000, 50, valid) == 0 && !valid);
        valid = false;
        assert(ulp::hp_mapped_time(1000, 1000, 200, valid) == 0 && !valid);
    }
    // 3. End-to-end simulation of broadcast without publish() Q20-vs-integer rounding:
    // LP stamps broadcast at T2 using fixed_ticks_to_us(T2 - origin, ratio) while
    // s.rtc_ticks/s.now_us remain at previous poll T1 < T2; HP reads stamp == T2.
    {
        uint64_t seed         = 0x123456789abcdef0ULL;
        unsigned saw_raw_skew = 0;
        for (unsigned i = 0; i < 2000; ++i) {
            seed                 = seed * 6364136223846793005ULL + 1;
            const uint32_t rate  = 100000U + static_cast<uint32_t>(seed % 100001U);
            const auto     ratio = ulp::tick_ratio(rate);
            const uint64_t t1    = 1000000ULL + (seed & 0x3ffffULL);
            const uint64_t gap   = 1ULL + ((seed >> 18U) % rate);
            const uint64_t t2    = t1 + gap;
            const uint64_t s_now = ulp::fixed_ticks_to_us(t1, ratio);
            const uint64_t b_us  = ulp::fixed_ticks_to_us(t2, ratio);
            const uint64_t hp_t  = ulp::ticks_to_us(t2, rate) + 500000ULL;
            uint64_t       elapsed{};
            assert(ulp::hp_rtc_elapsed_ticks(t2, t1, rate, elapsed) && elapsed == gap);
            const uint64_t lp_now    = s_now + ulp::ticks_to_us(elapsed, rate);
            bool           raw_valid = true;
            (void)ulp::mapped_time(b_us, lp_now, hp_t, raw_valid);
            if (!raw_valid) ++saw_raw_skew;
            bool           hp_valid = true;
            const uint64_t mapped   = ulp::hp_mapped_time(b_us, lp_now, hp_t, hp_valid);
            assert(hp_valid && mapped >= hp_t - 2 && mapped <= hp_t);
        }
        assert(saw_raw_skew > 0);
    }
    // 4. Deployed ULP resident keeps 0x4260 as Unknown while HP normalize_resident_state()
    // recovers Closing with matching broadcast timestamps and fail-closed boundaries.
    {
        hcp::ContinuousResponder rs;
        const uint64_t           t1 = 1'000'000;
        const uint64_t           t2 = 1'300'000;
        feedback(rs, 0x0260, 0x0014, t1, 9);
        assert(rs.snapshot().state == DoorState::Closing && rs.snapshot().state_valid);

        feedback(rs, 0x4260, 0x0014, t2, 9);
        const auto& lp = rs.snapshot();
        assert(lp.state == DoorState::Unknown && !lp.state_valid);
        assert(lp.raw_state == 0x4260 && lp.raw_registers[2] == 0x4260);
        assert(lp.last_broadcast_us == t2 && lp.last_state_us == t1);

        auto s = lp;
        ulp::normalize_resident_state(s);
        assert(s.state == DoorState::Closing && s.state_valid);
        assert(s.last_state_us == t2 && s.last_feedback_us == t2);

        const uint64_t lp_now       = t2 + 5'000;
        const uint64_t hp_now       = 5'000'000;
        bool           state_ok     = s.state_valid;
        bool           broadcast_ok = s.raw_feedback_valid;
        const uint64_t hp_state_us = ulp::hp_mapped_time(s.last_state_us, lp_now, hp_now, state_ok);
        const uint64_t hp_bcast_us =
            ulp::hp_mapped_time(s.last_broadcast_us, lp_now, hp_now, broadcast_ok);
        assert(state_ok && broadcast_ok && hp_state_us == hp_bcast_us &&
               hp_state_us == hp_now - 5'000);

        bool future_ok = true;
        assert(ulp::hp_mapped_time(lp_now + ulp::hp_report_skew_margin_us + 1, lp_now, hp_now,
                                   future_ok) == 0 &&
               !future_ok);
        bool preboot_ok = true;
        assert(ulp::hp_mapped_time(0, 2'000'000, 1'000'000, preboot_ok) == 0 && !preboot_ok);

        // Fail-closed boundaries on normalize_resident_state():
        for (const uint16_t unknown :
             {uint16_t{0x1234}, uint16_t{0x2160}, uint16_t{0x4160}, uint16_t{0xFF00}}) {
            hcp::ContinuousResponder u;
            feedback(u, unknown, 0x0014, t2, 9);
            auto snap = u.snapshot();
            ulp::normalize_resident_state(snap);
            assert(snap.state == DoorState::Unknown && !snap.state_valid);
        }

        // Short broadcast without register 2 stays invalid.
        {
            hcp::ContinuousResponder short_rx;
            feedback(short_rx, 0x4260, 0x0014, t1, 9);
            feedback(short_rx, 0x4260, 0x0014, t2, 2);
            auto snap = short_rx.snapshot();
            assert(!snap.state_valid && snap.raw_register_count == 2 && snap.raw_registers[2] == 0);
            ulp::normalize_resident_state(snap);
            assert(!snap.state_valid);
        }

        // Invalidated feedback (transport loss) and !bus_seen stay invalid.
        {
            auto snap = lp;
            rs.invalidate_feedback();
            auto inv = rs.snapshot();
            ulp::normalize_resident_state(inv);
            assert(!inv.state_valid && !inv.raw_feedback_valid);

            snap.bus_seen = false;
            ulp::normalize_resident_state(snap);
            assert(!snap.state_valid);
        }

        // Mismatched raw_state != raw_registers[2] stays invalid.
        {
            auto snap      = lp;
            snap.raw_state = 0x4060;
            ulp::normalize_resident_state(snap);
            assert(!snap.state_valid);
        }

        // Already-valid snapshot (0x4060) is left untouched.
        {
            hcp::ContinuousResponder closed;
            feedback(closed, 0x4060, 0x0014, t1, 9);
            auto snap = closed.snapshot();
            ulp::normalize_resident_state(snap);
            assert(snap.state == DoorState::Closed && snap.state_valid && snap.last_state_us == t1);
        }

        // 3-register broadcast with invalid position 0xFFFF still recovers 0x4260 state &
        // timestamps.
        {
            hcp::ContinuousResponder three_reg;
            uint8_t                  p[15] = {0, 0x10, 0x9d, 0x31, 0, 3, 6};
            hcp::put_u16(p + 9, 0xFFFF);
            hcp::put_u16(p + 11, 0x4260);
            const auto n = hcp::append_crc(p, 13, sizeof(p));
            assert(three_reg.process(p, n, nullptr, 0, t2) == 0);
            auto snap = three_reg.snapshot();
            assert(!snap.state_valid && !snap.position_valid);
            ulp::normalize_resident_state(snap);
            assert(snap.state == DoorState::Closing && snap.state_valid);
            assert(!snap.position_valid);
            assert(snap.last_state_us == t2 && snap.last_feedback_us == t2);
        }
    }
    {
        // HP report freshness: broadcast last_bus_us recency and active-seqlock catch-up grace.
        using supramatic::GarageSnapshot;
        using supramatic::ulp::hp_report_seqlock_grace_us;
        using supramatic::ulp::hp_report_seqlock_stall_us;
        using supramatic::ulp::HpReportFreshness;
        using supramatic::ulp::State;
        constexpr uint32_t cookie = 0x12345678u;
        constexpr uint32_t hz     = 1'000'000u;

        HpReportFreshness freshness;
        bool              stamp_ok      = false;
        uint64_t          elapsed_ticks = 0;
        uint64_t          report_age_us = 0;

        State s{};
        s.magic     = supramatic::ulp::magic;
        s.schema    = supramatic::ulp::schema;
        s.cookie    = cookie;
        s.entries   = 1;
        s.rtc_ticks = 1'000'000;
        s.now_us    = 1'000'000;
        GarageSnapshot garage{};
        garage.bus_seen    = true;
        garage.last_bus_us = 1'000'000;

        // Fail-closed past bus_worker_max_age_us before any recent coherent baseline exists.
        assert(!freshness.update(1'600'000, false, 11u, s, garage, 1'600'000, hz, cookie, stamp_ok,
                                 elapsed_ticks, report_age_us));
        assert(!freshness.update(1'610'000, false, 13u, s, garage, 1'610'000, hz, cookie, stamp_ok,
                                 elapsed_ticks, report_age_us));

        // Establish coherent baseline, then verify broadcast last_bus_us extends recency.
        assert(freshness.update(2'000'000, true, 10u, s, garage, 1'000'000, hz, cookie, stamp_ok,
                                elapsed_ticks, report_age_us));
        assert(stamp_ok && elapsed_ticks == 0 && report_age_us == 0);

        assert(!freshness.update(2'650'000, true, 12u, s, garage, 1'650'000, hz, cookie, stamp_ok,
                                 elapsed_ticks, report_age_us));
        garage.last_bus_us = 1'400'000; // +400 ms ULP broadcast recency beyond s.rtc_ticks
        assert(freshness.update(2'650'000, true, 12u, s, garage, 1'650'000, hz, cookie, stamp_ok,
                                elapsed_ticks, report_age_us));
        assert(stamp_ok && elapsed_ticks == 650'000 && report_age_us == 650'000);

        // Implausible future garage.last_bus_us beyond skew margin is ignored.
        garage.last_bus_us = 1'650'000 + supramatic::ulp::hp_report_skew_margin_us + 1;
        assert(!freshness.update(2'650'000, true, 12u, s, garage, 1'650'000, hz, cookie, stamp_ok,
                                 elapsed_ticks, report_age_us));

        // Coherent stale sample beyond 500 ms without broadcast fails closed immediately.
        garage.last_bus_us = 1'000'000;
        assert(!freshness.update(2'500'001, true, 14u, s, garage, 1'500'001, hz, cookie, stamp_ok,
                                 elapsed_ticks, report_age_us));

        // Invalid identity fails closed even with fresh stamp.
        s.cookie = cookie + 1;
        assert(!freshness.update(2'000'000, true, 15u, s, garage, 1'000'000, hz, cookie, stamp_ok,
                                 elapsed_ticks, report_age_us));
        s.cookie = cookie;

        // Active seqlock grace holds across !coherent while sequence keeps changing.
        freshness.reset();
        s.rtc_ticks        = 1'000'000;
        s.now_us           = 1'000'000;
        garage.last_bus_us = 1'000'000;
        assert(freshness.update(1'000'000, true, 20u, s, garage, 1'000'000, hz, cookie, stamp_ok,
                                elapsed_ticks, report_age_us));
        assert(freshness.update(1'600'000, false, 21u, s, garage, 1'600'000, hz, cookie, stamp_ok,
                                elapsed_ticks, report_age_us));
        assert(freshness.update(1'640'000, false, 21u, s, garage, 1'640'000, hz, cookie, stamp_ok,
                                elapsed_ticks, report_age_us));
        assert(freshness.update(1'645'000, false, 23u, s, garage, 1'645'000, hz, cookie, stamp_ok,
                                elapsed_ticks, report_age_us));
        // Halted odd sequence past hp_report_seqlock_stall_us fails closed.
        assert(!freshness.update(1'645'000 + hp_report_seqlock_stall_us + 1, false, 23u, s, garage,
                                 1'645'000 + hp_report_seqlock_stall_us + 1, hz, cookie, stamp_ok,
                                 elapsed_ticks, report_age_us));

        // Hard ceiling at bus_worker_max_age_us + hp_report_seqlock_grace_us (1000 ms).
        freshness.reset();
        s.rtc_ticks        = 2'000'000;
        s.now_us           = 2'000'000;
        garage.last_bus_us = 2'000'000;
        assert(freshness.update(2'000'000, true, 30u, s, garage, 2'000'000, hz, cookie, stamp_ok,
                                elapsed_ticks, report_age_us));
        uint32_t seq = 31u;
        for (uint64_t t = 2'525'000; t <= 2'000'000 + 500'000 + hp_report_seqlock_grace_us;
             t += 25'000, seq += 2u) {
            assert(freshness.update(t, false, seq, s, garage, t, hz, cookie, stamp_ok,
                                    elapsed_ticks, report_age_us));
        }
        assert(!freshness.update(2'000'000 + 500'000 + hp_report_seqlock_grace_us + 1, false, seq,
                                 s, garage, 2'000'000 + 500'000 + hp_report_seqlock_grace_us + 1,
                                 hz, cookie, stamp_ok, elapsed_ticks, report_age_us));
    }
    std::puts("ULP IPC: lease expiry, epoch retirement, priority stop, one-shot pulses and LP "
              "feedback admission passed");
}
