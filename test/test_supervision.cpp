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
    HeapHistory        history;
    constexpr uint64_t bucket_ms = HeapHistory::bucket_seconds * 1000U;
    assert(history.count() == 0);
    history.observe(1000, 64015, 32001);
    history.observe(bucket_ms - 2, 40000, 48000); // Preserve the valid minimum.
    history.observe(bucket_ms - 1, 60007, 40000);
    history.observe(bucket_ms, 40000, 48000); // Keep this interval a gap.
    history.observe(2 * bucket_ms, 40000, 0);
    assert(history.count() == 3 && history.first_bucket() == 0);
    assert(history.at(0).free_bytes() == 60000 && history.at(0).largest_bytes() == 32000);
    assert(!history.at(1).present());
    assert(history.at(2).present() && history.at(2).largest_bytes() == 0);
    history.observe(3 * bucket_ms, 32000, 20000);
    for (uint32_t i = 4; i <= HeapHistory::capacity; ++i)
        history.observe(i * bucket_ms, 48000, 16000);
    assert(history.count() == HeapHistory::capacity && history.first_bucket() == 1);
    assert(!history.at(0).present() && history.at(1).largest_bytes() == 0);
    history.observe(900 * bucket_ms, 64000, 32000);
    assert(history.count() == HeapHistory::capacity && history.first_bucket() == 613);
    for (uint32_t i = 0; i < history.count() - 1; ++i) assert(!history.at(i).present());
    assert(history.at(history.count() - 1).largest_bytes() == 32000);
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
              "heap history and ghost-link evidence passed");
}
