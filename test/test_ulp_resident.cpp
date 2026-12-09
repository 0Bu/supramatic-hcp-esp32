// SPDX-License-Identifier: MIT
#include "ulp/resident_view.hpp"
#include "ulp/migration.hpp"
#include <array>
#include <cassert>
#include <cstdio>
using namespace supramatic;
using namespace supramatic::ulp;
int main() {
    {
        UlpReportSampling sampling;
        sampling.sample(false, UINT64_MAX);
        assert(!sampling.reads && !sampling.failures && !sampling.age_us);
        sampling.reset(true);
        sampling.sample(false, 501000);
        assert(sampling.reads == 1 && sampling.failures == 1 && sampling.failure_streak == 1 &&
               sampling.age_us == 501000);
        sampling.sample(true, 1200);
        assert(sampling.reads == 2 && sampling.failures == 1 && !sampling.failure_streak &&
               sampling.age_us == 1200);
        sampling.reads = sampling.failures = sampling.failure_streak = UINT32_MAX;
        sampling.sample(false, UINT64_MAX);
        assert(sampling.reads == UINT32_MAX && sampling.failures == UINT32_MAX &&
               sampling.failure_streak == UINT32_MAX && sampling.age_us == UINT32_MAX);
        sampling.reset(false);
        sampling.sample(false, 900000);
        assert(!sampling.reads && !sampling.failures && !sampling.age_us && !sampling.enabled);
    }
    const ResidentLayout layouts[] = {
        {{1, 552, 80, 448, 24, 104, 104, 44, 136, 16, 32, 144, 216, 16, 48, 64, 64, 168, 28}},
        {{1, 560, 80, 456, 24, 104, 104, 44, 136, 16, 32, 144, 224, 16, 48, 64, 72, 176, 28}}};
    for (const auto& layout : layouts) {
        Contract c{};
        std::memcpy(c.magic, "HCPULP1", 8);
        c.schema          = 1;
        c.reserve         = 8160;
        c.immutable_bytes = 6000;
        c.shared_offset   = 6400;
        c.shared_bytes    = layout.word[1];
        c.report_offset   = 104;
        assert(resident_layout_valid(c, layout));
        std::array<uint32_t, reserve_bytes / 4> memory{};
        auto store = [&](uint32_t offset, const void* p, size_t bytes) {
            assert(offset % 4 == 0 && bytes % 4 == 0 && offset + bytes <= memory.size() * 4);
            std::memcpy(reinterpret_cast<uint8_t*>(memory.data()) + offset, p, bytes);
        };
        const auto base  = c.shared_offset + c.report_offset;
        memory[base / 4] = 2;
        State state{};
        state.cookie        = 123;
        state.entries       = 1;
        state.rtc_ticks     = 9999;
        state.control_epoch = 21;
        state.last_action   = 0x0140;
        GarageSnapshot garage{};
        garage.state         = DoorState::Stopped;
        garage.state_valid   = true;
        garage.last_state_us = 8765;
        hcp::Counters counters{};
        counters.status_polls  = 42;
        const uint32_t startup = 0x1234000c;
        store(base + 4, &startup, 4);
        store(base + 8, &state, sizeof(state));
        store(base + layout.word[11] + layout.word[16], &garage, sizeof(garage));
        store(base + layout.word[11] + layout.word[17], &counters, sizeof(counters));
        const uint32_t tail    = base + layout.word[3] - 88;
        const uint32_t sizes[] = {17, 19};
        store(tail, sizes, 8);
        const uint64_t when = 123456;
        store(tail + 8, &when, 8);
        memory[(tail + 16) / 4] = 0xaabbccdd;
        memory[(tail + 24) / 4] = 0x12345678;
        unsigned reads          = 0;
        auto     read           = [&](uint32_t offset) {
            assert(offset % 4 == 0 && offset >= c.shared_offset &&
                                 offset < c.shared_offset + c.shared_bytes);
            ++reads;
            return memory[offset / 4];
        };
        ResidentReport report{};
        assert(read_resident_report(c, layout, read, report));
        assert(report.state.cookie == 123 && report.state.rtc_ticks == 9999);
        assert(report.startup_bytes == startup && report.garage.state == DoorState::Stopped);
        assert(report.garage.state_valid && report.garage.last_state_us == 8765);
        assert(report.counters.status_polls == 42 && report.transfer_us == when);
        assert(report.frame_size == 17 && report.transfer_size == 19);
        assert(report.frame_header[0] == 0xdd && report.transfer[0] == 0x78);
        // No private command-engine bytes are copied or interpreted on the HP.
        assert(reads == 2 + 1 + sizeof(State) / 4 + sizeof(GarageSnapshot) / 4 +
                            sizeof(hcp::Counters) / 4 + 88 / 4);
        const auto retained = report;
        // A frame can keep the seqlock busy across every fixed 10-ms read.
        // Exercise the real reader and polling policy without freshening a
        // cached timestamp. A permanently busy writer must still age out.
        struct SamplingResult {
            uint64_t maximum_age{};
            unsigned copies{}, attempts{}, rtc_reads{};
        };
        auto sample_stream = [&](auto schedule, bool stuck) {
            SamplingResult result;
            ResidentReport cached{};
            uint64_t       next{};
            for (uint64_t now = 0; now < 750000; now += 1000) {
                if (now < next) continue;
                State published     = state;
                published.rtc_ticks = now * 150000 / 1000000;
                published.now_us    = now;
                store(base + 8, &published, sizeof(published));
                memory[base / 4] = stuck || now % 10000 < 8000 ? 3 : 4;
                ++result.attempts;
                const bool copied = read_resident_report(
                    c, layout,
                    [&](uint32_t offset) {
                        ++result.rtc_reads;
                        return read(offset);
                    },
                    cached);
                result.copies += copied;
                next           = schedule(now, copied);
                const auto age = now - ticks_to_us(cached.state.rtc_ticks, 150000);
                if (age > result.maximum_age) result.maximum_age = age;
            }
            return result;
        };
        const auto old_schedule   = [](uint64_t now, bool) { return now + 10000; };
        const auto aliased        = sample_stream(old_schedule, false);
        const auto resampled      = sample_stream(next_report_poll_us, false);
        const auto stopped_writer = sample_stream(next_report_poll_us, true);
        assert(aliased.copies == 0 && aliased.maximum_age > bus_worker_max_age_us);
        assert(resampled.copies > 50 && resampled.maximum_age < bus_worker_max_age_us);
        assert(stopped_writer.copies == 0 && stopped_writer.maximum_age > bus_worker_max_age_us);
        assert(stopped_writer.rtc_reads == stopped_writer.attempts);
        report           = retained;
        memory[base / 4] = 3;
        assert(!read_resident_report(c, layout, read, report));
        assert(report.state.rtc_ticks == retained.state.rtc_ticks);
        memory[base / 4] = 4;
        auto torn        = [&](uint32_t offset) {
            const auto v = read(offset);
            if (offset == base + 8) memory[base / 4] += 2;
            return v;
        };
        assert(!read_resident_report(c, layout, torn, report));
        assert(report.garage.last_state_us == retained.garage.last_state_us);
        for (unsigned i = 0; i < 19; ++i) {
            auto bad    = layout;
            bad.word[i] = 0xffff;
            assert(!resident_layout_valid(c, bad));
        }
        auto bad          = c;
        bad.shared_offset = 0xfffffff8;
        assert(!resident_layout_valid(bad, layout));
        bad              = c;
        bad.shared_bytes = 0xffffffff;
        assert(!resident_layout_valid(bad, layout));
        bad                 = c;
        bad.immutable_bytes = 6001;
        assert(!resident_layout_valid(bad, layout));
    }
    migration::Receipt proof{};
    proof.magic            = 0x554d4731;
    proof.phase            = migration::Passed;
    proof.nonce            = 42;
    proof.source_cookie    = 1;
    proof.target_cookie    = 3;
    proof.bit_cycles       = 323;
    proof.tick_hz          = 136000;
    proof.source_gap_ticks = proof.maximum_gap_ticks = 30000;
    proof.keeper_status = proof.keeper_replies = proof.target_status = 3;
    proof.takeover_us                                                = 60;
    proof.release_us                                                 = 150;
    proof.check                                                      = migration::checksum(proof);
    assert(migration::passed(proof));
    for (unsigned i = 0; i < 12; ++i) {
        auto bad = proof;
        if (i == 0) bad.maximum_gap_ticks = 30001;
        if (i == 1) bad.source_cookie = bad.target_cookie;
        if (i == 2) bad.keeper_status = 2;
        if (i == 3) bad.target_status = 2;
        if (i == 4) bad.keeper_errors = 1;
        if (i == 5) bad.takeover_us = 1000;
        if (i == 6) bad.release_us = 1000;
        if (i == 7) bad.restored = 1;
        if (i == 8) bad.error = 1;
        if (i == 9) bad.phase = migration::Failed;
        if (i == 10) bad.owner_confirmed = 2;
        if (i == 11) bad.bit_cycles = 199;
        bad.check = migration::checksum(bad);
        assert(!migration::passed(bad));
    }
    // Reset/recovery inhibition confirmation must not deadlock on a faulted or halted ULP.
    {
        State state{};
        state.control_epoch    = 7;
        state.control_sequence = 12;
        state.inhibited        = 1;
        // Not started, not inhibited, or inhibit control block not yet published -> false.
        assert(
            !reset_inhibit_confirmed(false, true, true, true, 1'000'000, 1'001'000, 7, 12, state));
        assert(
            !reset_inhibit_confirmed(true, true, false, true, 1'000'000, 1'001'000, 7, 12, state));
        assert(
            !reset_inhibit_confirmed(true, true, true, false, 1'000'000, 1'001'000, 7, 12, state));
        // Alive ULP must still echo epoch, inhibited=1, and control_sequence >= drain_sequence.
        assert(reset_inhibit_confirmed(true, true, true, true, 1'000'000, 1'001'000, 7, 12, state));
        state.control_sequence = 10;
        assert(
            !reset_inhibit_confirmed(true, true, true, true, 1'000'000, 1'001'000, 7, 12, state));
        state.control_sequence = 12;
        state.inhibited        = 0;
        assert(
            !reset_inhibit_confirmed(true, true, true, true, 1'000'000, 1'001'000, 7, 12, state));
        state.inhibited     = 1;
        state.control_epoch = 6;
        assert(
            !reset_inhibit_confirmed(true, true, true, true, 1'000'000, 1'001'000, 7, 12, state));
        // Alive ULP with monotonic timing/pin/stack faults still confirms reset inhibition once
        // it echoes drain_sequence and inhibited=1.
        state.control_epoch    = 7;
        state.rx_timing_errors = 1;
        state.tx_timing_errors = 1;
        state.pin_faults       = 1;
        state.stack_faults     = 1;
        assert(reset_inhibit_confirmed(true, true, true, true, 1'000'000, 1'001'000, 7, 12, state));
        state.control_sequence = 10;
        assert(
            !reset_inhibit_confirmed(true, true, true, true, 1'000'000, 1'001'000, 7, 12, state));
        // Sequence wraparound across UINT32_MAX.
        state.control_sequence = 0;
        assert(reset_inhibit_confirmed(true, true, true, true, 1'000'000, 1'001'000, 7, 0xfffffffeU,
                                       state));
        // Halted ULP (report_recent == false): must wait strictly past lease_us after publishing
        // inhibit=1 before confirming, and must reject non-monotonic clock regression.
        state.inhibited = 0;
        assert(!reset_inhibit_confirmed(true, false, true, true, 1'000'000, 999'999, 7, 12, state));
        assert(!reset_inhibit_confirmed(true, false, true, true, 1'000'000, 1'000'000 + lease_us, 7,
                                        12, state));
        assert(reset_inhibit_confirmed(true, false, true, true, 1'000'000, 1'000'001 + lease_us, 7,
                                       12, state));
    }
    // update_inhibit_confirmed(): live healthy drain vs. quiet disconnected fault-free resident.
    {
        State state{};
        state.magic            = magic;
        state.schema           = schema;
        state.cookie           = 99;
        state.entries          = 1;
        state.bit_cycles       = 322;
        state.control_epoch    = 7;
        state.control_sequence = 12;
        state.inhibited        = 1;

        assert(!update_inhibit_confirmed(false, true, true, true, true, 1'000'000, 1'001'000, 7, 12,
                                         99, state));
        assert(!update_inhibit_confirmed(true, true, false, true, true, 1'000'000, 1'001'000, 7, 12,
                                         99, state));
        assert(update_inhibit_confirmed(true, true, true, true, true, 1'000'000, 1'001'000, 7, 12,
                                        99, state));

        // Disconnected quiet path (!report_recent): requires fault-free resident & > lease_us,
        // even if stale LP state.inhibited was 0 from before unplugging.
        state.inhibited = 0;
        assert(!update_inhibit_confirmed(true, false, false, true, true, 1'000'000,
                                         1'000'000 + lease_us, 7, 12, 99, state));
        assert(update_inhibit_confirmed(true, false, false, true, true, 1'000'000,
                                        1'000'001 + lease_us, 7, 12, 99, state));
        for (unsigned fault = 0; fault < 7; ++fault) {
            auto bad = state;
            if (fault == 0) bad.pin_faults = 1;
            if (fault == 1) bad.stack_faults = 1;
            if (fault == 2) bad.rx_timing_errors = 1;
            if (fault == 3) bad.tx_timing_errors = 1;
            if (fault == 4) bad.cookie = 98;
            if (fault == 5) bad.entries = 2;
            if (fault == 6) bad.bit_cycles = 199;
            assert(!update_inhibit_confirmed(true, false, false, true, true, 1'000'000,
                                             1'000'001 + lease_us, 7, 12, 99, bad));
        }
    }
    std::puts("ULP resident view: old/new opaque layouts, bounds, torn reads and original "
              "timestamps passed");
}
