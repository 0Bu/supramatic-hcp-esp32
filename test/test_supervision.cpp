// SPDX-License-Identifier: AGPL-3.0-only
#include "logic/supervision.hpp"
#include "logic/network_watch.hpp"
#include <cassert>
#include <cstdio>
using namespace supramatic::monitoring;
int main() {
    HeapWatch heap;
    assert(!heap.observe(100, 4095));
    assert(!heap.observe(299999, 6000)); // Neither OTA nor a small recovery ends the episode.
    assert(heap.observe(300100, 4096));
    assert(!heap.observe(300101, 8192));
    assert(!heap.observe(UINT32_MAX - 999, 4095));
    assert(heap.observe(299001, 4095)); // 32-bit clock wrap.
    assert(
        !heap.observe(300000, 2048, true)); // Active OTA excuses critical heap and clears arming.
    assert(!heap.observe(600000, 2048, false)); // Re-arms cleanly only after OTA finishes.
    assert(heap.observe(900000, 2048, false));
    Continuity health;
    assert(!health.observe(10, true, 5000));
    assert(!health.observe(1010, true, 5000));
    assert(!health.observe(6010, true, 5000)); // A sampling gap earns no credit.
    for (unsigned now = 7010; now < 11010; now += 1000) assert(!health.observe(now, true, 5000));
    assert(health.observe(11010, true, 5000));
    assert(!health.observe(12010, false, 5000));
    ProbeTicket probe;
    const auto  first = probe.begin(100);
    assert(first && !probe.begin(200) && !probe.expired(15099));
    assert(probe.expired(15100) && !probe.complete(first + 1));
    assert(probe.complete(first));
    const auto second = probe.begin(16000);
    assert(second != first && !probe.complete(first) && probe.pending);
    RestartLedger record;
    record.check = checksum(record);
    assert(valid(record));
    for (unsigned i = 0; i < 3; ++i) assert(charge(record, 1U << i));
    assert(record.count == 3 && !charge(record, 8));
    ++record.check;
    assert(!valid(record) && !charge(record, 1));
    HeapTrend trend;
    for (unsigned i = 0; i < 24; ++i) trend.append(20000 - i * 100, 12000);
    assert(trend.count == 12 && trend.change() == -1100);
    using namespace supramatic::network;
    LinkWatch link;
    for (unsigned i = 0; i < 5; ++i)
        assert(link.observe(Probe::Silent, false, true).action == Action::None);
    assert(link.observe(Probe::Reachable, false).action == Action::None);
    for (unsigned i = 0; i < 3; ++i)
        assert(link.observe(Probe::Silent, true).action == Action::None);
    assert(link.observe(Probe::Silent, true, true).action == Action::Reassociate);
    assert(link.observe(Probe::Silent, true, true).action ==
           Action::None); // One attempt per baseline.
    link = {};
    for (unsigned i = 0; i < 9; ++i)
        assert(link.observe(Probe::Unavailable, true, true).action == Action::None);
    assert(link.observe(Probe::Unavailable, true, true).action == Action::Reassociate);
    std::puts("Supervision: hysteresis, clock wrap, continuity, callback tickets, restart budget, "
              "and ghost-link evidence passed");
}
