// SPDX-License-Identifier: AGPL-3.0-only
#include "../spikes/ulp-hcp/main/shared/probe.h"
#include "../spikes/ulp-hcp/main/shared/neutral.h"
#include "../spikes/ulp-hcp/main/shared/restart_proof.h"
#include "logic/hcp_uap1.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
namespace {
std::vector<uint8_t> request(unsigned count, unsigned opcode, unsigned counter = 0x42) {
    std::vector<uint8_t> b   = {2,
                                0x17,
                                0x9c,
                                0xb9,
                                0,
                                (uint8_t)count,
                                0x9c,
                                0x41,
                                0,
                                2,
                                4,
                                (uint8_t)counter,
                                (uint8_t)opcode,
                                0,
                                0,
                                0,
                                0};
    const auto           crc = poc_crc(b.data(), b.size() - 2);
    b[b.size() - 2]          = (uint8_t)crc;
    b.back()                 = (uint8_t)(crc >> 8);
    return b;
}
} // namespace
int main() {
    assert(poc_crc(reinterpret_cast<const uint8_t*>("123456789"), 9) == 0x4b37);
    uint8_t  random[256];
    uint32_t seed = 1;
    for (unsigned len = 1; len <= 256; ++len) {
        for (unsigned i = 0; i < len; ++i) {
            seed      = 1664525U * seed + 1013904223U;
            random[i] = (uint8_t)(seed >> 24U);
        }
        uint16_t incremental = 0xffff;
        for (unsigned i = 0; i < len; ++i) incremental = poc_crc_step(incremental, random[i]);
        assert(incremental == poc_crc(random, len));
    }
    for (unsigned count : {2U, 5U, 8U})
        for (unsigned op : {1U, 2U, 3U, 4U})
            for (unsigned counter : {0U, 0x42U, 0x80U, 0xffU}) {
                auto                       p = request(count, op, counter);
                uint8_t                    expected[21], actual[21];
                supramatic::hcp::Responder reference;
                const auto                 n =
                    reference.process(p.data(), p.size(), expected, sizeof(expected), 100);
                const auto k = poc_neutral(p.data(), p.size(), actual, sizeof(actual));
                assert(k == (int)n && std::memcmp(expected, actual, n) == 0);
                assert(poc_poll_kind(p.data()) == (count == 5              ? POC_POLL_SCAN
                                                   : count == 8 && op == 3 ? POC_POLL_STATUS
                                                                           : POC_POLL_NONE));
                if (count == 8) assert(poc_u16(actual + 7) == 0 && poc_u16(actual + 9) == 0);
                const auto before     = p;
                const auto input_size = p.size();
                p.resize(21);
                assert(poc_neutral(p.data(), input_size, p.data(), p.size()) == (int)n);
                p = before;
                p.back() ^= 1;
                assert(poc_neutral(p.data(), p.size(), actual, sizeof(actual)) == -1);
            }
    // Malformed/foreign/broadcast inputs never become action replies.
    auto    p = request(8, 3);
    uint8_t out[21];
    for (unsigned where : {0U, 1U, 2U, 4U, 6U, 8U, 10U}) {
        auto bad = p;
        bad[where] ^= 0x40;
        auto crc            = poc_crc(bad.data(), bad.size() - 2);
        bad[bad.size() - 2] = (uint8_t)crc;
        bad.back()          = (uint8_t)(crc >> 8);
        std::memset(out, 0xa5, sizeof(out));
        const int expected = where == 0 ? -3 : where == 1 ? -4 : -2;
        assert(poc_neutral(bad.data(), bad.size(), out, sizeof(out)) == expected);
        for (auto v : out) assert(v == 0xa5);
    }
    assert(poc_neutral(p.data(), p.size(), out, 20) == -2);
    const uint8_t startup[]   = {2,  '0', '1', '2', '3', 'A', 'B', 'C', 'D', 3,
                                 10, 1,   1,   1,   1,   1,   1,   1,   1};
    const auto    startup_crc = poc_crc(startup, sizeof(startup));
    assert(startup_crc == 48127 && poc_startup_envelope(startup, sizeof(startup)));
    std::memset(out, 0xa5, sizeof(out));
    assert(poc_classify(startup, sizeof(startup), out, sizeof(out), startup_crc, 0) == -5);
    assert(poc_classify(startup, sizeof(startup), out, sizeof(out), startup_crc, 1) == -1);
    for (auto v : out) assert(v == 0xa5);
    for (unsigned i = 0; i < sizeof(startup); ++i) {
        auto changed = std::vector<uint8_t>(startup, startup + sizeof(startup));
        changed[i]   = 0xff;
        assert(!poc_startup_envelope(changed.data(), changed.size()));
        assert(poc_classify(changed.data(), changed.size(), out, sizeof(out),
                            poc_crc(changed.data(), changed.size()), 0) == -1);
    }
    for (unsigned i = 1; i <= 8; ++i) {
        auto changed = std::vector<uint8_t>(startup, startup + sizeof(startup));
        changed[i]   = changed[i] == 'A' ? 'B' : 'A';
        assert(poc_startup_envelope(changed.data(), changed.size()));
    }
    assert(!poc_startup_envelope(startup, 11)); // Complete prefix without its SOH train.
    assert(!poc_startup_envelope(nullptr, sizeof(startup)));
    for (unsigned n = 12; n <= 256; ++n) {
        std::vector<uint8_t> preamble(startup, startup + 11);
        preamble.resize(n, 1);
        const auto c = poc_crc(preamble.data(), preamble.size());
        assert(poc_classify(preamble.data(), preamble.size(), out, sizeof(out), c, 0) == -5);
        assert(poc_classify(preamble.data(), preamble.size(), out, sizeof(out), c, 1) != -5);
        for (auto v : out) assert(v == 0xa5);
        preamble.back() = 2;
        assert(!poc_startup_envelope(preamble.data(), preamble.size()));
    }
    std::vector<uint8_t> too_long(startup, startup + 11);
    too_long.resize(257, 1);
    assert(!poc_startup_envelope(too_long.data(), too_long.size()));
    poc_rx_trace rx_trace{};
    uint32_t     starts[POC_TRACE_STARTS];
    for (unsigned i = 0; i < POC_TRACE_STARTS; ++i) starts[i] = 0xfffff000U + i * 4000U;
    poc_capture_rx(&rx_trace, starts, 20, 1, 0, 323, 32558, 90000);
    assert(rx_trace.sequence == 2 && rx_trace.bytes == 20 && rx_trace.captured == 20);
    assert(rx_trace.frame_index == 1 && rx_trace.rtu_before == 0);
    assert(rx_trace.bit_cycles == 323 && rx_trace.gap_cycles == 32558);
    assert(rx_trace.classified_cycle == 90000);
    for (unsigned i = 0; i < 20; ++i) assert(rx_trace.starts[i] == starts[i]);
    assert(rx_trace.starts[2] - rx_trace.starts[1] == 4000); // Counter wrap.
    poc_capture_rx(&rx_trace, starts, 32, 2, 1, 322, 32500, 123456);
    assert(rx_trace.bytes == 20 && rx_trace.frame_index == 1 && rx_trace.rtu_before == 0);
    rx_trace = {};
    poc_capture_rx(&rx_trace, nullptr, 20, 1, 0, 323, 32558, 90000);
    assert(rx_trace.sequence == 0);
    poc_capture_rx(&rx_trace, starts, 3, 1, 0, 323, 32558, 90000);
    assert(rx_trace.sequence == 0);
    poc_capture_rx(&rx_trace, starts, 257, 1, 0, 323, 32558, 90000);
    assert(rx_trace.sequence == 0);
    poc_capture_rx(&rx_trace, starts, 256, 7, 1, 323, 32558, 90000);
    assert(rx_trace.bytes == 256 && rx_trace.captured == POC_TRACE_STARTS);
    assert(rx_trace.frame_index == 7 && rx_trace.rtu_before == 1);
    for (unsigned i = 0; i < POC_TRACE_STARTS; ++i) assert(rx_trace.starts[i] == starts[i]);
    auto protected_frame = request(8, 3);
    protected_frame.back() ^= 1;
    assert(poc_classify(protected_frame.data(), protected_frame.size(), out, sizeof(out),
                        poc_crc(protected_frame.data(), protected_frame.size()), 0) == -1);
    // The master's valid scans of other accessories are not corrupted frames.
    for (unsigned address = 1; address < 248; ++address) {
        if (address == 2) continue;
        auto scan             = request(5, 2);
        scan[0]               = (uint8_t)address;
        const auto c          = poc_crc(scan.data(), scan.size() - 2);
        scan[scan.size() - 2] = (uint8_t)c;
        scan.back()           = (uint8_t)(c >> 8U);
        assert(poc_neutral(scan.data(), scan.size(), out, sizeof(out)) == -3);
        scan.back() ^= 1;
        assert(poc_neutral(scan.data(), scan.size(), out, sizeof(out)) == -1);
    }
    poc_crc_trace trace{};
    p.back() ^= 1;
    const auto residue = poc_crc(p.data(), p.size());
    assert(residue);
    poc_capture_crc(&trace, p.data(), p.size(), residue);
    assert(trace.sequence == 2 && trace.bytes == p.size() && trace.residue == residue);
    for (unsigned i = 0; i < p.size(); ++i)
        assert(((trace.words[i / 4] >> (8 * (i % 4))) & 255) == p[i]);
    const auto first = trace;
    poc_capture_crc(&trace, random, 256, 1);
    assert(std::memcmp(&trace, &first, sizeof(trace)) == 0);
    trace = {};
    poc_capture_crc(&trace, random, 257, 1);
    assert(trace.sequence == 0);
    poc_capture_crc(&trace, random, 256, 0);
    assert(trace.sequence == 0);
    poc_capture_crc(&trace, random, 256, 1);
    assert(trace.sequence == 2 && trace.bytes == 256);
    for (unsigned i = 0; i < 256; ++i)
        assert(((trace.words[i / 4] >> (8 * (i % 4))) & 255) == random[i]);
    uint8_t    broadcast[] = {0, 0x10, 0x9d, 0x31, 0, 1, 2, 0, 0, 0, 0};
    const auto crc         = poc_crc(broadcast, 9);
    broadcast[9]           = (uint8_t)crc;
    broadcast[10]          = (uint8_t)(crc >> 8);
    assert(poc_neutral(broadcast, sizeof(broadcast), out, sizeof(out)) == 0);
    poc_report a{}, b{};
    for (unsigned byte = 0; byte <= 255; ++byte) {
        const uint16_t symbol = poc_tx_symbol((uint8_t)byte);
        assert((symbol & 1U) == 0 && (symbol >> 10U) == 1);
        assert(((symbol >> 1U) & 255U) == byte);
        unsigned ones = 0;
        for (unsigned i = 0; i < 8; ++i) ones += (byte >> i) & 1U;
        assert(((symbol >> 9U) & 1U) == (ones & 1U));
    }
    poc_report timing{};
    timing.crc_errors = 1;
    poc_record_timing(&timing, 1, 120, 2);
    assert(timing.timing_errors == 2 && timing.tx_timing_errors == 2);
    assert(timing.rx_timing_errors == 0 && timing.tx_max_late_cycles == 120);
    poc_record_timing(&timing, 0, 108, 1);
    assert(timing.timing_errors == 3 && timing.rx_timing_errors == 1);
    assert(timing.rx_max_late_cycles == 108 && timing.max_late_cycles == 120);
    poc_record_timing(&timing, 1, 107, 0);
    assert(timing.timing_errors == 3 && timing.tx_timing_errors == 2);
    assert(timing.tx_max_late_cycles == 120 && timing.crc_errors == 1);
    a.magic = b.magic = POC_MAGIC;
    a.cookie = b.cookie = 17;
    a.entries = b.entries = 1;
    a.samples             = 100;
    b.samples             = 500;
    a.rtc_ticks           = 1000;
    b.rtc_ticks           = 50000;
    b.max_rtc_gap         = 200;
    assert(poc_survived(&a, &b, 17, 272));
    uint32_t nonce = 0;
    assert(poc_restart_nonce("survive 1234ABcd", &nonce) && nonce == 0x1234abcd);
    for (const auto* text : {"survive", "survive 00000000", "survive 123456789", "survive 1234567",
                             "survive 1234567g", "otherxx 12345678"})
        assert(!poc_restart_nonce(text, &nonce));
    assert(!poc_restart_nonce(nullptr, &nonce));
    assert(!poc_restart_nonce("survive 12345678", nullptr));
    poc_restart_receipt receipts[POC_REQUIRED_RESTARTS]{};
    for (unsigned i = 0; i < POC_REQUIRED_RESTARTS; ++i) {
        auto before = a, after = b;
        before.samples     = i * 1000 + 100;
        after.samples      = i * 1000 + 500;
        before.rtc_ticks   = i * 100000 + 1000;
        after.rtc_ticks    = i * 100000 + 50000;
        before.max_rtc_gap = after.max_rtc_gap = 200;
        receipts[i] = {nonce, i + 1, 3, 1, poc_restart_take(&before), poc_restart_take(&after)};
    }
    assert(poc_restart_set_valid(receipts, nonce, 17, 272));
    assert(!poc_restart_set_valid(receipts, nonce + 1, 17, 272));
    assert(!poc_restart_set_valid(receipts, nonce, 18, 272));
    const auto receipt = receipts[3];
    for (unsigned fault = 0; fault < 9; ++fault) {
        receipts[3] = receipt;
        if (fault == 0) receipts[3].reset_reason = 11;
        if (fault == 1) receipts[3].pass = 0;
        if (fault == 2) receipts[3].nonce++;
        if (fault == 3) receipts[3].index = 3;
        if (fault == 4) receipts[3].after.entries = 2;
        if (fault == 5) receipts[3].after.max_rtc_gap = 273;
        if (fault == 6) receipts[3].before.pin_faults = 1;
        if (fault == 7) receipts[3].before.samples = receipts[2].after.samples;
        if (fault == 8) receipts[3].after.samples = receipts[3].before.samples;
        assert(!poc_restart_set_valid(receipts, nonce, 17, 272));
    }
    for (unsigned fault = 0; fault < 9; ++fault) {
        auto bad = b;
        if (fault == 0) bad.entries = 2;
        if (fault == 1) bad.cookie = 18;
        if (fault == 2) bad.max_rtc_gap = 273;
        if (fault == 3) bad.pin_faults = 1;
        if (fault == 4) bad.samples = a.samples;
        if (fault == 5) bad.samples = 0;
        if (fault == 6) bad.rtc_ticks = 0;
        if (fault == 7) bad.hcp_enabled = 1;
        if (fault == 8) bad.stack_faults = 1;
        assert(!poc_survived(&a, &bad, 17, 272));
    }
    a.samples   = 0xfffffff0;
    b.samples   = 100;
    a.rtc_ticks = 0xfffffff0;
    b.rtc_ticks = 1000;
    assert(poc_survived(&a, &b, 17, 272)); // Wrap is distinct from a backwards/reset counter.
    assert(!poc_can_arm(4, 0, &b));
    assert(!poc_can_arm(5, 1, &b));
    assert(poc_can_arm(5, 0, &b));
    b.entries = 2;
    assert(!poc_can_arm(5, 0, &b));
    poc_report      gaps{};
    poc_gap_tracker previous{};
    gaps.crc_errors  = 1;
    gaps.rtu_started = 1;
    poc_observe_gap(&gaps, &previous, 100, POC_POLL_STATUS);
    poc_observe_gap(&gaps, &previous, 200, POC_POLL_STATUS);
    assert(gaps.status_replies == 2 && gaps.hcp_max_gap_ticks == 100);
    poc_observe_gap(&gaps, &previous, 2000000, POC_POLL_SCAN);
    assert(gaps.gap_epoch == 1 && gaps.scan_replies == 1 && gaps.hcp_max_gap_ticks == 0);
    assert(gaps.status_replies == 2 && gaps.crc_errors == 1);
    assert(gaps.rtu_started == 1);
    poc_observe_gap(&gaps, &previous, 4000000, POC_POLL_STATUS);
    assert(gaps.hcp_max_gap_ticks == 0);
    poc_observe_gap(&gaps, &previous, 4000100, POC_POLL_STATUS);
    assert(gaps.hcp_max_gap_ticks == 100);
    previous.ticks = 0xfffffff0;
    poc_observe_gap(&gaps, &previous, 200, POC_POLL_STATUS);
    assert(gaps.hcp_max_gap_ticks == 216);
    std::puts("ULP PoC: independent neutral vectors, no actions, malformed admission, "
              "reset/stall/cookie failures, scan/status timing epochs and HCP stage gate passed");
}
