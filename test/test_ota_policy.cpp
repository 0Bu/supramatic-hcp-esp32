// SPDX-License-Identifier: AGPL-3.0-only
#include "logic/ota_policy.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace supramatic;
using namespace supramatic::ota;
#if defined(CONFIG_SUPRAMATIC_MATTER_SETUP) || defined(SUPRAMATIC_PROFILE_HOMEKIT_MATTER)
static_assert(supramatic::ota::heap_reserve_bytes == 48000, "matter reserve regression");
static_assert(supramatic::ota::stream_heap_reserve_bytes == 32000,
              "matter stream reserve regression");
static_assert(supramatic::ota::largest_block_reserve_bytes == 16000,
              "matter block reserve regression");
#else
static_assert(supramatic::ota::heap_reserve_bytes == 96000, "reserve regression");
static_assert(supramatic::ota::stream_heap_reserve_bytes == 96000, "stream reserve regression");
static_assert(supramatic::ota::largest_block_reserve_bytes == 64000, "reserve regression");
#endif
int main() {
    TransferBudget transfer{1000, 1000};
    assert(!transfer.failure(10999));
    assert(transfer.failure(11000));
    transfer.progress_ms = 290000;
    assert(!transfer.failure(299999));
    transfer.progress_ms = 300000;
    assert(transfer.failure(301000));
    assert(transfer.failure(999));
    for (const auto* text : {"0.2.20-dev", "1.0.0-dev", "65535.65535.65535-dev"}) {
        const auto parsed = version(text);
        assert(parsed.valid && parsed.channel == ReleaseChannel::Development);
    }
    for (const auto* text : {"0.2.20", "1.0.0", "65535.65535.65535"}) {
        const auto parsed = version(text);
        assert(parsed.valid && parsed.channel == ReleaseChannel::Stable);
    }
    for (const auto* text :
         {"00.2.20-dev", "0.2.20-dev-more", "0.2.65536-dev", "0.2.65536", "0..2-dev", "0.2.3.4-dev",
          "-1.2.3-dev", "0.2.3-dev\n", "0.02.3", "0.2.3+build", "0.2.3-rc.1", "0.2.3\n"})
        assert(!version(text).valid);
    uint8_t image[app_prefix_bytes]{};
    image[0]  = 0xe9;
    image[12] = 9;
    image[32] = 0x32;
    image[33] = 0x54;
    image[34] = 0xcd;
    image[35] = 0xab;
    std::memcpy(image + 0x30, "0.2.21-dev", 11);
    std::memcpy(image + 0x50, "supramatic-hcp-esp32", 20);
    Descriptor descriptor{};
    std::memcpy(image + 288, &descriptor, sizeof(descriptor));
    assert(!check_prefix(image, sizeof(image), "0.2.20-dev"));
    assert(check_prefix(image, sizeof(image), "0.2.21-dev"));
    assert(check_prefix(image, sizeof(image), "0.2.22-dev"));
    assert(check_prefix(image, sizeof(image) - 1, "0.2.20-dev"));
    for (auto offset : {size_t(0), size_t(12), size_t(32), size_t(0x50), size_t(288), size_t(304),
                        size_t(328), size_t(336), size_t(340), size_t(351)}) {
        image[offset] ^= 1;
        assert(check_prefix(image, sizeof(image), "0.2.20-dev"));
        image[offset] ^= 1;
    }
    for (auto offset : {size_t(352), size_t(368), size_t(372), size_t(383)}) {
        image[offset] ^= 1;
        assert(check_prefix(image, sizeof(image), "0.2.20-dev"));
        image[offset] ^= 1;
    }
#ifdef SUPRAMATIC_HCP_ULP
    uint8_t selected[128];
    std::memcpy(selected, image + 384, 128);
    selected[32] ^= 1;
    // A bridge admits only its independently verified active resident. The
    // compiled cold fallback is no substitute for that live kernel identity.
    assert(check_prefix(image, sizeof(image), "0.2.20-dev", UploadMode::Development, selected));
    image[384 + 32] ^= 1;
    assert(!check_prefix(image, sizeof(image), "0.2.20-dev", UploadMode::Development, selected));
    assert(check_prefix(image, sizeof(image), "0.2.20-dev"));
    image[384 + 32] ^= 1;
    for (size_t offset = 384; offset < 512; ++offset) {
        image[offset] ^= 1;
        assert(check_prefix(image, sizeof(image), "0.2.20-dev"));
        image[offset] ^= 1;
    }
    image[340] = 0; // A legacy UART image cannot enter the ULP rollback family.
    assert(check_prefix(image, sizeof(image), "0.2.20-dev"));
    image[340] = 1;
#endif
    // A release channel is bound to the version and the complete signed descriptor.
    std::memcpy(image + 0x30, "0.2.21", sizeof("0.2.21"));
    assert(check_prefix(image, sizeof(image), "0.2.20-dev")); // Stable version with dev descriptor.
    const char stable_channel[sizeof(descriptor.identity.channel)] = "stable";
    std::memcpy(descriptor.identity.channel, stable_channel, sizeof(stable_channel));
    std::memcpy(image + 288, &descriptor, sizeof(descriptor));
    assert(!check_prefix(image, sizeof(image), "0.2.20-dev"));
    assert(!check_prefix(image, sizeof(image), "0.2.20"));
    assert(check_prefix(image, sizeof(image), "0.2.21-dev"));
    assert(check_prefix(image, sizeof(image), "0.2.21"));
    assert(check_prefix(image, sizeof(image), "0.2.22"));
    assert(check_prefix(image, sizeof(image), "0.2.20-dev", UploadMode::DisconnectedBench));
    image[335] ^= 1; // Stable descriptor padding remains part of the identity.
    assert(check_prefix(image, sizeof(image), "0.2.20-dev"));
    image[335] ^= 1;
#ifdef SUPRAMATIC_HCP_ULP
    assert(check_prefix(image, sizeof(image), "0.2.20-dev", UploadMode::Development, selected));
    image[384 + 32] ^= 1;
    assert(!check_prefix(image, sizeof(image), "0.2.20-dev", UploadMode::Development, selected));
    assert(check_prefix(image, sizeof(image), "0.2.20-dev"));
    image[384 + 32] ^= 1;
#endif
    std::memcpy(image + 0x30, "0.2.21-dev", sizeof("0.2.21-dev"));
    assert(check_prefix(image, sizeof(image), "0.2.20-dev")); // Dev version with stable descriptor.
    const Descriptor development{};
    std::memcpy(image + 288, &development, sizeof(development));
    assert(check_prefix(image, sizeof(image), "0.2.20")); // No stable-to-dev channel downgrade.
    assert(!check_prefix(image, sizeof(image), "0.2.20-dev", UploadMode::DisconnectedBench));
    Health            health{1000, true, true, false, false, 180000, 131072, 8000};
    GarageObservation bus{};
    bus.responder_ready  = true;
    bus.published_us     = 1000000;
    bus.stack_free_bytes = 1800;
    assert(healthy(health, bus, 1000000));
    assert(healthy(health, bus, 1500000));
    assert(!healthy(health, bus, 1501000));
    assert(!healthy(health, bus, 999000));
    for (unsigned bad = 0; bad < 7; ++bad) {
        auto h = health;
        if (bad == 0) h.connected = false;
        if (bad == 1) h.hap_ready = false;
        if (bad == 2) h.storage_fault = true;
        if (bad == 3) h.wifi_pending = true;
        if (bad == 4) h.free_internal = heap_reserve_bytes - 1;
        if (bad == 5) h.largest_internal = largest_block_reserve_bytes - 1;
        if (bad == 6) h.owner_stack = 4095;
        assert(!healthy(h, bus, 1000000));
        const uint32_t expected[] = {WifiUnavailable,  HapUnavailable, StorageFault,
                                     WifiTrial,        HeapReserve,    LargestBlockReserve,
                                     OwnerStackReserve};
        assert(health_issues(h, bus, 1000000) == expected[bad]);
    }
    for (unsigned bad = 0; bad < 3; ++bad) {
        auto b = bus;
        if (bad == 0) b.responder_ready = false;
        if (bad == 1) b.published_us = 499999;
        if (bad == 2) b.stack_free_bytes = 1023;
        const uint32_t expected[] = {HcpUnavailable, HcpStale, HcpStackReserve};
        assert(health_issues(health, b, 1000000) == expected[bad]);
    }
    // Custom streaming floor lowers only the free-heap threshold, never largest-block or non-heap
    // faults.
    {
        auto h             = health;
        h.free_internal    = 45000;
        h.largest_internal = largest_block_reserve_bytes;
        assert(!healthy(h, bus, 1000000));
        assert(healthy(h, bus, 1000000, 32000));
        h.free_internal = 31999;
        assert(health_issues(h, bus, 1000000, 32000) == HeapReserve);
        h.free_internal    = 45000;
        h.largest_internal = largest_block_reserve_bytes - 1;
        assert(health_issues(h, bus, 1000000, 32000) == LargestBlockReserve);
        h.largest_internal = largest_block_reserve_bytes;
        h.connected        = false;
        assert(health_issues(h, bus, 1000000, 32000) == WifiUnavailable);
        h.connected  = true;
        h.sampled_ms = 0;
        assert(health_issues(h, bus, 1000000, 32000) == OwnerStale);
        h.sampled_ms       = 1000;
        auto b             = bus;
        b.stack_free_bytes = 1023;
        assert(health_issues(h, b, 1000000, 32000) == HcpStackReserve);
    }
    // A sample earlier within the same millisecond is fresh, never in the future.
    bus.published_us = 1000500;
    assert(healthy(health, bus, 1000501));
    assert(!healthy(health, bus, 1000499));
    bus.published_us = 1000000;
    assert(bench_quiet(bus));
    bus.garage.bus_seen = true;
    assert(!bench_quiet(bus));
    ProtocolWatch progress;
    bus.garage.last_bus_us = bus.garage.last_state_us = bus.garage.last_error_us = 1000000;
    bus.garage.state_valid = bus.garage.actuator_error_valid = true;
    bus.garage.state                                         = DoorState::Closed;
    assert(!progress.observe(bus, 1000000)); // Heartbeat alone proves no protocol exchange.
    bus.counters.status_polls = bus.transport.replies = 1;
    assert(progress.observe(bus, 1000000));
    bus.published_us       = 3000001;
    bus.garage.last_bus_us = bus.garage.last_state_us = bus.garage.last_error_us = 3000001;
    assert(!progress.observe(bus, 3000001)); // Broadcasts alone cannot prove reply progress.
    ++bus.counters.status_polls;
    ++bus.transport.replies;
    assert(progress.observe(bus, 3000001));
    Probation trial{1000};
    using D = Probation::Decision;
    assert(trial.step(1000, true) == D::Wait);
    assert(trial.step(31000, true) == D::Wait); // Unobserved time does not count.
    trial = {1000};
    for (uint64_t t = 1000; t < 31000; t += 250) assert(trial.step(t, true) == D::Wait);
    assert(trial.step(31000, true) == D::Confirm);
    trial = {1000};
    assert(trial.step(1000, true) == D::Wait);
    assert(trial.step(20000, false) == D::Wait);
    assert(trial.step(20001, true) == D::Wait);
    for (uint64_t t = 20251; t <= 50000; t += 250) assert(trial.step(t, true) == D::Wait);
    assert(trial.step(50001, true) == D::Confirm);
    trial = {1000};
    assert(trial.step(60999, false) == D::Wait);
    assert(trial.step(61000, true) == D::Rollback);
    assert(trial.step(999, true) == D::Rollback);
    // HTTP allocations may temporarily consume a large free block. A new image
    // must still recover the entire original reserve before permanent confirmation.
    trial = {1000};
    assert(trial.step(1000, true, true) == D::Wait);
    for (uint64_t t = 1250; t <= 31000; t += 250) assert(trial.step(t, true, false) == D::Wait);
    assert(trial.step(31001, true, true) == D::Confirm);

    // Bounded quiesce, headroom streaks, and HTTP route shedding policies.
    OtaQuiesceState quiesce{};
    assert(!ota_quiesce_step(quiesce, false));
    assert(quiesce.held == 0 && !ota_quiesce_exhausted(quiesce, true));
    for (uint32_t i = 0; i < ota_quiesce_max_cycles; ++i) assert(ota_quiesce_step(quiesce, true));
    assert(ota_quiesce_exhausted(quiesce, true));
    assert(!ota_quiesce_step(quiesce, true));
    assert(!ota_quiesce_step(quiesce, false) && quiesce.held == 0);

    assert(!headroom_ok(validation_heap_reserve_bytes - 1, validation_largest_block_bytes,
                        validation_heap_reserve_bytes, validation_largest_block_bytes));
    assert(!headroom_ok(validation_heap_reserve_bytes, validation_largest_block_bytes - 1,
                        validation_heap_reserve_bytes, validation_largest_block_bytes));
    assert(headroom_ok(validation_heap_reserve_bytes, validation_largest_block_bytes,
                       validation_heap_reserve_bytes, validation_largest_block_bytes));
    unsigned streak = 0;
    streak = headroom_streak_next(streak, validation_stable_samples, 24000, 12000, 24000, 12000);
    assert(streak == 1);
    streak = headroom_streak_next(streak, validation_stable_samples, 24000, 11999, 24000, 12000);
    assert(streak == 0);
    streak = headroom_streak_next(streak, validation_stable_samples, 24000, 12000, 24000, 12000);
    assert(streak == 1);
    streak = headroom_streak_next(streak, validation_stable_samples, 24000, 12000, 24000, 12000);
    assert(streak == 2);

    assert(http_route_exempt_from_heap_shedding("/ota/status", false));
    assert(http_route_exempt_from_heap_shedding("/ota/stable/status", false));
    assert(http_route_exempt_from_heap_shedding("/session", false));
    assert(http_route_exempt_from_heap_shedding("/ota", true));
    assert(http_route_exempt_from_heap_shedding("/ota/stable/check", true));
    assert(http_route_exempt_from_heap_shedding("/ota/stable/install", true));
    assert(http_route_exempt_from_heap_shedding("/ota/recover", true));
    assert(!http_route_exempt_from_heap_shedding("/status", false));
    assert(!http_route_exempt_from_heap_shedding("/mcp", true));
    assert(!http_route_exempt_from_heap_shedding("/syslog", false));
    assert(!http_route_exempt_from_heap_shedding("/motion", true));

    assert(http_route_allowed_during_transfer("/ota/status", false));
    assert(http_route_allowed_during_transfer("/ota/stable/status", false));
    assert(http_route_allowed_during_transfer("/debug/ulp", false));
    assert(http_route_allowed_during_transfer("/debug/ulp/flash", false));
    assert(!http_route_allowed_during_transfer("/status", false));
    assert(!http_route_allowed_during_transfer("/ota/status", true));
    assert(!http_route_allowed_during_transfer("/ota/stable/install", true));
    assert(!http_route_allowed_during_transfer("/ota", true));
    trial = {1000};
    assert(trial.step(1000, true, false) == D::Wait);
    assert(trial.step(60999, true, false) == D::Wait);
    assert(trial.step(61000, true, true) == D::Rollback);
    trial = {1000};
    assert(trial.step(1000, true) == D::Wait);
    assert(trial.step(20000, false, true) == D::Wait);
    assert(trial.step(31000, true, true) == D::Wait);
    std::puts("OTA policy: signed identity fields, version/channel admission, resource/freshness "
              "gates and probation boundaries passed");
}
