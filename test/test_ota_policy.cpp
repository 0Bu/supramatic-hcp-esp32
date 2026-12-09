// SPDX-License-Identifier: MIT
#include "logic/ota_policy.hpp"
#ifdef SUPRAMATIC_HCP_ULP
#include "logic/ulp_continuation.hpp"
#endif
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
static_assert(supramatic::ota::stream_largest_block_reserve_bytes == 8192,
              "matter stream block reserve regression");
#else
static_assert(supramatic::ota::heap_reserve_bytes == 96000, "reserve regression");
static_assert(supramatic::ota::stream_heap_reserve_bytes == 96000, "stream reserve regression");
static_assert(supramatic::ota::largest_block_reserve_bytes == 64000, "reserve regression");
static_assert(supramatic::ota::stream_largest_block_reserve_bytes == 64000,
              "stream block reserve regression");
#endif
static_assert(supramatic::ota::validation_heap_reserve_bytes == 24576,
              "validation heap floor must match documented 24 KiB");
static_assert(supramatic::ota::validation_largest_block_bytes == 12288,
              "validation block floor must match documented 12 KiB");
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
    {
        // LAN-only previous-slot rollback allows returning to an older stable image only when
        // running is stable, mode is Development, and version + ELF SHA match RollbackTarget.
        std::array<uint8_t, sizeof(image)> prev_stable{};
        std::memcpy(prev_stable.data(), image, sizeof(image));
        std::memcpy(prev_stable.data() + 0x30, "0.2.20", sizeof("0.2.20"));
        Descriptor prev_desc{};
        std::memcpy(prev_desc.identity.channel, stable_channel, sizeof(stable_channel));
        std::memcpy(prev_stable.data() + 288, &prev_desc, sizeof(prev_desc));
        uint8_t prev_elf[32]{};
        std::memset(prev_elf, 0x77, sizeof(prev_elf));
        std::memcpy(prev_stable.data() + 0xb0, prev_elf, sizeof(prev_elf));
        const RollbackTarget target{"0.2.20", prev_elf};
#ifdef SUPRAMATIC_HCP_ULP
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                            UploadMode::Development, selected, &target));
        prev_stable[384 + 32] ^= 1;
        assert(!check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                             UploadMode::Development, selected, &target));
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                            UploadMode::Development, selected, nullptr));
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                            UploadMode::DisconnectedBench, selected, &target));
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21-dev",
                            UploadMode::Development, selected, &target));
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.20",
                            UploadMode::Development, selected, &target));
        const RollbackTarget wrong_version{"0.2.19", prev_elf};
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                            UploadMode::Development, selected, &wrong_version));
        uint8_t wrong_elf[32]{};
        std::memset(wrong_elf, 0x78, sizeof(wrong_elf));
        const RollbackTarget bad_elf{"0.2.20", wrong_elf};
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                            UploadMode::Development, selected, &bad_elf));
        prev_stable[384 + 32] ^= 1;
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                            UploadMode::Development, selected, &target));
#else
        assert(!check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                             UploadMode::Development, &target));
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                            UploadMode::Development, nullptr));
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                            UploadMode::DisconnectedBench, &target));
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21-dev",
                            UploadMode::Development, &target));
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.20",
                            UploadMode::Development, &target));
        const RollbackTarget wrong_version{"0.2.19", prev_elf};
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                            UploadMode::Development, &wrong_version));
        uint8_t wrong_elf[32]{};
        std::memset(wrong_elf, 0x78, sizeof(wrong_elf));
        const RollbackTarget bad_elf{"0.2.20", wrong_elf};
        assert(check_prefix(prev_stable.data(), prev_stable.size(), "0.2.21",
                            UploadMode::Development, &bad_elf));
#endif
    }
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
    // Custom streaming floors lower the free-heap and largest-block thresholds for open HTTPS
    // streams without weakening the default non-stream reserves or non-heap faults.
    {
        auto h             = health;
        h.free_internal    = 45000;
        h.largest_internal = 10000;
        assert(!healthy(h, bus, 1000000));
        assert(healthy(h, bus, 1000000, 32000, 8192));
        h.free_internal    = stream_heap_reserve_bytes;
        h.largest_internal = stream_largest_block_reserve_bytes;
        assert(healthy(h, bus, 1000000, stream_heap_reserve_bytes,
                       stream_largest_block_reserve_bytes));
        if (stream_heap_reserve_bytes < heap_reserve_bytes ||
            stream_largest_block_reserve_bytes < largest_block_reserve_bytes) {
            assert(!healthy(h, bus, 1000000));
        }
        h.free_internal = stream_heap_reserve_bytes - 1;
        assert(health_issues(h, bus, 1000000, stream_heap_reserve_bytes,
                             stream_largest_block_reserve_bytes) == HeapReserve);
        h.free_internal    = stream_heap_reserve_bytes;
        h.largest_internal = stream_largest_block_reserve_bytes - 1;
        assert(health_issues(h, bus, 1000000, stream_heap_reserve_bytes,
                             stream_largest_block_reserve_bytes) == LargestBlockReserve);
        h.largest_internal = stream_largest_block_reserve_bytes;
        h.connected        = false;
        assert(health_issues(h, bus, 1000000, stream_heap_reserve_bytes,
                             stream_largest_block_reserve_bytes) == WifiUnavailable);
        h.connected  = true;
        h.sampled_ms = 0;
        assert(health_issues(h, bus, 1000000, stream_heap_reserve_bytes,
                             stream_largest_block_reserve_bytes) == OwnerStale);
        h.sampled_ms       = 1000;
        auto b             = bus;
        b.stack_free_bytes = 1023;
        assert(health_issues(h, b, 1000000, stream_heap_reserve_bytes,
                             stream_largest_block_reserve_bytes) == HcpStackReserve);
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
#ifdef SUPRAMATIC_HCP_ULP
    {
        namespace c                 = supramatic::ulp::continuation;
        const uint8_t contract[128] = HCP_ULP_CONTRACT_BYTES;
        uint8_t       from_elf[32]{}, to_elf[32]{};
        std::memset(from_elf, 0x11, sizeof(from_elf));
        std::memset(to_elf, 0x22, sizeof(to_elf));

        ulp::flash::Receipt f{};
        f.magic  = 0x55465031;
        f.state  = ulp::flash::Passed;
        f.nonce  = 12;
        f.cookie = 7;
        std::memcpy(f.elf, from_elf, 32);
        f.written = f.verified = f.erased = ulp::flash::bytes * ulp::flash::passes;
        f.restored                        = 1;
        f.pass                            = ulp::flash::passes;
        f.scans                           = 1;
        f.gap                             = 21030;
        f.check                           = ulp::flash::checksum(f);

        c::Receipt r{};
        r.magic  = 0x55434f31;
        r.state  = c::Probation;
        r.cookie = 7;
        r.nonce  = 42;
        std::memcpy(r.from, from_elf, 32);
        std::memcpy(r.to, to_elf, 32);
        std::memcpy(r.root, from_elf, 32);
        std::memcpy(r.contract, contract, 128);
        r.root_nonce = f.nonce;
        r.root_check = f.check;
        r.gap        = 21030;
        r.scans      = 1;
        r.polls      = 1000;
        r.replies    = 1000;
        r.bit_cycles = 322;
        r.epoch      = 1;
        r.check      = c::checksum(r);

        GarageObservation o{};
        const uint64_t    now         = 5'000'000;
        o.responder_ready             = true;
        o.published_us                = now;
        o.garage.bus_seen             = true;
        o.garage.state_valid          = true;
        o.garage.actuator_error_valid = true;
        o.garage.state                = DoorState::Closed;
        o.garage.last_bus_us = o.garage.last_state_us = o.garage.last_error_us = now;
        o.counters.scan_polls                                                  = 1;
        o.counters.status_polls                                                = 1200;
        o.transport.replies                                                    = 1200;
        o.transport.ulp                      = {true, true, 7, 1, 322};
        o.transport.ulp.control_epoch        = 2;
        o.transport.ulp.inhibited            = true;
        o.transport.ulp.max_status_gap_ticks = 21030;
        o.transport.ulp.last_status_us       = 0;

        // Before the first fresh status reply on HP: awaiting_first_status holds while held is
        // false.
        assert(c::continuity_state(r, f, to_elf, contract, o, now) ==
               c::ContinuityState::AwaitingFirstStatus);
        assert(!c::held(r, f, to_elf, contract, o, now));
        assert(c::awaiting_first_status(r, f, to_elf, contract, o, now));

        // Any continuity defect fails awaiting_first_status immediately.
        auto bad                    = o;
        bad.transport.ulp.inhibited = false;
        assert(c::continuity_state(r, f, to_elf, contract, bad, now) == c::ContinuityState::Lost);
        assert(!c::awaiting_first_status(r, f, to_elf, contract, bad, now));
        bad                             = o;
        bad.transport.ulp.control_epoch = 1; // unchanged HP epoch
        assert(!c::awaiting_first_status(r, f, to_elf, contract, bad, now));
        bad                     = o;
        bad.counters.crc_errors = 1;
        assert(!c::awaiting_first_status(r, f, to_elf, contract, bad, now));
        bad              = o;
        bad.garage.state = DoorState::Opening;
        assert(!c::awaiting_first_status(r, f, to_elf, contract, bad, now));
        bad                     = o;
        bad.counters.scan_polls = 2;
        assert(!c::awaiting_first_status(r, f, to_elf, contract, bad, now));

        // Once the first fresh status arrives, held becomes true and awaiting_first_status clears.
        o.transport.ulp.last_status_us = now;
        assert(c::continuity_state(r, f, to_elf, contract, o, now) == c::ContinuityState::Held);
        assert(c::held(r, f, to_elf, contract, o, now));
        assert(!c::awaiting_first_status(r, f, to_elf, contract, o, now));
    }
    // Disconnected AtomS3 Lite policy: resident_intact, bus_absent, cold_disconnected,
    // allow_disconnected_ulp health, and disconnected_continuity_intact.
    {
        namespace c                 = supramatic::ulp::continuation;
        const uint8_t contract[128] = HCP_ULP_CONTRACT_BYTES;
        uint8_t       from_elf[32]{}, to_elf[32]{};
        std::memset(from_elf, 0x11, sizeof(from_elf));
        std::memset(to_elf, 0x22, sizeof(to_elf));

        GarageObservation o{};
        const uint64_t    now = ulp::disconnected_quiet_us;
        o.responder_ready     = false;
        o.published_us        = now;
        o.stack_free_bytes    = 1500;
        o.transport.ulp       = {true, true, 7, 1, 322};
        // Floating GPIO5 noise while unplugged must be tolerated when driver/pin/stack are clean.
        o.transport.frame_errors  = 5;
        o.transport.parity_errors = 3;
        o.counters.crc_errors     = 9;

        assert(ulp::resident_intact(o, now));
        assert(ulp::bus_absent(o, now));
        assert(ulp::cold_disconnected(o, now));
        assert(!ulp::cold_disconnected(o, ulp::disconnected_quiet_us - 1));

        Health h{
            now / 1000, true, true, false, false, heap_reserve_bytes, largest_block_reserve_bytes,
            4096};
        assert(health_issues(h, o, now) == HcpUnavailable);
        assert(healthy(h, o, now, heap_reserve_bytes, largest_block_reserve_bytes, true));

        auto bad_ulp                     = o;
        bad_ulp.transport.ulp.pin_faults = 1;
        assert(!ulp::resident_intact(bad_ulp, now));
        assert(!healthy(h, bad_ulp, now, heap_reserve_bytes, largest_block_reserve_bytes, true));
        bad_ulp                          = o;
        bad_ulp.transport.fifo_overflows = 1;
        assert(!ulp::resident_intact(bad_ulp, now));

        c::Receipt dr{};
        dr.magic  = c::disconnected_magic;
        dr.state  = c::Probation;
        dr.cookie = 7;
        dr.nonce  = 88;
        std::memcpy(dr.from, from_elf, 32);
        std::memcpy(dr.to, to_elf, 32);
        std::memcpy(dr.contract, contract, 128);
        dr.bit_cycles = 322;
        dr.check      = c::checksum(dr);

        // Disconnected receipt never passes live valid() or root_valid().
        assert(!c::valid(dr));
        assert(c::disconnected_valid(dr));
        assert(c::disconnected_continuity_intact(dr, to_elf, contract, o, now));

        // Any HCP2 drive activity invalidates disconnected continuity immediately.
        for (unsigned defect = 0; defect < 6; ++defect) {
            auto active = o;
            if (defect == 0) active.counters.accepted_requests = 1;
            if (defect == 1) active.counters.status_polls = 1;
            if (defect == 2) active.counters.scan_polls = 1;
            if (defect == 3) active.transport.replies = 1;
            if (defect == 4) {
                active.responder_ready    = true;
                active.garage.bus_seen    = true;
                active.garage.last_bus_us = now;
            }
            if (defect == 5) active.transport.ulp.last_status_us = now;
            assert(!c::disconnected_continuity_intact(dr, to_elf, contract, active, now));
        }
    }
    {
        namespace c = supramatic::ulp::continuation;
        GarageObservation o{};
        const uint64_t    now         = 5'000'000;
        o.responder_ready             = true;
        o.published_us                = now;
        o.garage.bus_seen             = true;
        o.garage.state_valid          = true;
        o.garage.actuator_error_valid = true;
        o.garage.state                = DoorState::Closed;
        o.garage.last_bus_us = o.garage.last_state_us = o.garage.last_error_us = now;
        o.counters.scan_polls                                                  = 1;
        o.counters.status_polls                                                = 1200;
        o.transport.replies                                                    = 1200;
        o.transport.ulp                      = {true, true, 7, 1, 322};
        o.transport.ulp.control_epoch        = 2;
        o.transport.ulp.max_status_gap_ticks = 21030;
        o.transport.ulp.last_status_us       = now;

        // Cold boot (no continuation receipt) and healthy live ULP allow fault recovery.
        c::Receipt empty{};
        assert(c::fault_recovery(empty, o, now));

        // Idle/terminal receipt states from live or prior disconnected OTA allow recovery;
        // active/in-flight states reject it.
        for (const auto magic : {c::live_magic, c::disconnected_magic}) {
            for (const auto state : {c::Confirmed, c::Failed, c::Retryable}) {
                c::Receipt r{};
                r.magic = magic;
                r.state = state;
                r.check = c::checksum(r);
                assert(c::fault_recovery(r, o, now));
            }
            for (const auto state : {c::Empty, c::Receiving, c::Selected, c::Probation,
                                     c::CommitReady, c::Cancelling}) {
                c::Receipt r{};
                r.magic = magic;
                r.state = state;
                r.check = c::checksum(r);
                assert(!c::fault_recovery(r, o, now));
            }
            c::Receipt bad_check{};
            bad_check.magic = magic;
            bad_check.state = c::Failed;
            bad_check.check = c::checksum(bad_check) + 1;
            assert(!c::fault_recovery(bad_check, o, now));
        }

        // Corrupt receipt magic fails closed.
        c::Receipt bad_magic{};
        bad_magic.magic = 0x12345678;
        assert(!c::fault_recovery(bad_magic, o, now));

        // Unhealthy ULP continuity blocks fault recovery even with an idle receipt.
        auto bad_obs         = o;
        bad_obs.garage.state = DoorState::Opening;
        assert(!c::fault_recovery(empty, bad_obs, now));
        bad_obs              = o;
        bad_obs.published_us = 1;
        assert(!c::fault_recovery(empty, bad_obs, now));
        bad_obs                     = o;
        bad_obs.counters.crc_errors = 1;
        assert(!c::fault_recovery(empty, bad_obs, now, 0));
        bad_obs                           = o;
        bad_obs.transport.ulp.rx_max_late = bad_obs.transport.ulp.bit_cycles / 3;
        assert(!c::fault_recovery(empty, bad_obs, now));
        bad_obs                       = o;
        bad_obs.transport.ulp.entries = 2;
        assert(!c::fault_recovery(empty, bad_obs, now));
        bad_obs                                = o;
        bad_obs.transport.ulp.verified_at_boot = false;
        assert(!c::fault_recovery(empty, bad_obs, now));
    }
#endif
    std::puts("OTA policy: signed identity fields, version/channel admission, resource/freshness "
              "gates and probation boundaries passed");
}
