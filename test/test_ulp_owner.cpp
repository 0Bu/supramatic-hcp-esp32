// SPDX-License-Identifier: AGPL-3.0-only
#include "../spikes/ulp-hcp/main/shared/owner_state.h"
#include <cassert>
#include <cstdio>
#include <cstring>

int main() {
    uint8_t         contract[32] = {1}, other_contract[32] = {2};
    uint8_t         from[32] = {3}, to[32] = {4};
    poc_owner_state owner{};
    owner.magic      = POC_OWNER_MAGIC;
    owner.schema     = POC_OWNER_SCHEMA;
    owner.cookie     = 91;
    owner.generation = 1;
    std::memcpy(owner.contract, contract, 32);
    owner.check = poc_owner_checksum(owner);
    assert(poc_owner_valid(owner, contract));
    assert(!poc_owner_valid(owner, other_contract));
    // Corruption anywhere in retained state must not admit the consumer.
    for (size_t i = 0; i < sizeof(owner); ++i) {
        auto bad = owner;
        reinterpret_cast<uint8_t*>(&bad)[i] ^= 1;
        assert(!poc_owner_valid(bad, contract));
    }
    poc_handoff ticket{};
    ticket.nonce      = 0x12345678;
    ticket.pending    = 1;
    ticket.generation = 2;
    std::memcpy(ticket.from_elf, from, 32);
    std::memcpy(ticket.to_elf, to, 32);
    assert(poc_handoff_valid(ticket, from, to, 2));
    assert(!poc_handoff_valid(ticket, from, to, 1));
    assert(!poc_handoff_valid(ticket, to, to, 2));
    assert(!poc_handoff_valid(ticket, from, other_contract, 2));
    for (unsigned field = 0; field < 4; ++field) {
        auto bad = ticket;
        if (field == 0) bad.nonce = 0;
        if (field == 1) bad.pending = 0;
        if (field == 2) bad.pass = 1;
        if (field == 3) bad.generation = 3;
        assert(!poc_handoff_valid(bad, from, to, 2));
    }
    poc_restart_snapshot a{POC_MAGIC, 91, 1, 1000, 10000, 93, 0, 0, 0};
    auto                 b = a;
    b.samples += 240000;
    b.rtc_ticks += 120 * 136000;
    assert(poc_handoff_survived(a, b, 91, 272, 136000));
    assert(!poc_handoff_survived(a, b, 92, 272, 136000));
    assert(!poc_handoff_survived(a, b, 91, 92, 136000));
    for (unsigned field = 0; field < 7; ++field) {
        auto bad = b;
        if (field == 0) bad.entries = 2;
        if (field == 1) bad.pin_faults = 1;
        if (field == 2) bad.stack_faults = 1;
        if (field == 3) bad.hcp_enabled = 1;
        if (field == 4) bad.rtc_ticks = a.rtc_ticks + 180 * 136000;
        if (field == 5) bad.max_rtc_gap = 273;
        if (field == 6) bad.samples = a.samples;
        assert(!poc_handoff_survived(a, bad, 91, 272, 136000));
    }
    poc_report baseline{};
    baseline.magic   = POC_MAGIC;
    baseline.cookie  = 91;
    baseline.entries = baseline.hcp_enabled = baseline.rtu_started = 1;
    baseline.status_replies = baseline.polls = baseline.replies = 200;
    baseline.rx_bytes                                           = 10000;
    baseline.hcp_max_gap_ticks                                  = 21437;
    auto current                                                = baseline;
    current.status_replies += 100;
    current.polls += 100;
    current.replies += 100;
    current.rx_bytes += 1000;
    assert(poc_hcp_continuity(baseline, current, 91, 272));
    for (unsigned field = 0; field < 13; ++field) {
        auto bad = current;
        if (field == 0) ++bad.crc_errors;
        if (field == 1) ++bad.rx_timing_errors;
        if (field == 2) ++bad.tx_timing_errors;
        if (field == 3) ++bad.gap_epoch;
        if (field == 4) ++bad.startup_frames;
        if (field == 5) bad.hcp_max_gap_ticks += 10719;
        if (field == 6) bad.status_replies = 199;
        if (field == 7) bad.entries = 2;
        if (field == 8) ++bad.parity_errors;
        if (field == 9) ++bad.framing_errors;
        if (field == 10) ++bad.overflows;
        if (field == 11) ++bad.malformed;
        if (field == 12) ++bad.unsupported_frames;
        assert(!poc_hcp_continuity(baseline, bad, 91, 272));
    }
    std::printf("ULP owner: corruption, identity, target, deadline and bus-gap refusals passed; "
                "guard=%zu\n",
                sizeof(owner));
}
