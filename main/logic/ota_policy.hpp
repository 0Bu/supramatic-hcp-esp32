// SPDX-License-Identifier: MIT
#pragma once
#include "garage_state.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#ifdef SUPRAMATIC_HCP_ULP
#include "ulp_product_contract.h"
#endif

namespace supramatic::ota {
#ifdef SUPRAMATIC_HCP_ULP
inline constexpr size_t app_prefix_bytes = 512;
#else
inline constexpr size_t app_prefix_bytes = 384;
#endif
inline constexpr size_t slot_bytes = 0x380000;
struct TransferBudget {
    uint64_t    started_ms{}, progress_ms{};
    const char* failure(uint64_t now) const {
        if (now < started_ms || now - started_ms >= 300000) return "Upload deadline exceeded";
        if (now < progress_ms || now - progress_ms >= 10000) return "Upload stalled";
        return nullptr;
    }
};
struct Identity {
    char     magic[16]  = "SMHCP-OTA-v1";
    char     board[24]  = "atoms3_lite_a131";
    char     channel[8] = "dev";
    uint32_t schema     = 1;
#ifdef SUPRAMATIC_HCP_ULP
    uint32_t flags = 1; // Legacy receivers reject the new RTC/ULP owner before erase.
#else
    uint32_t flags = 0;
#endif
    uint8_t reserved[8]{};
};
static_assert(sizeof(Identity) == 64);
// Keep the v1 identity byte-for-byte so installed 0.6.11 receivers can install this bridge.
// New receivers additionally require the signed capability record at offset 352.
struct Capabilities {
    char magic[16] = "SMHCP-CAPS-v1";
#if defined(CONFIG_SUPRAMATIC_MATTER_SETUP) || defined(SUPRAMATIC_PROFILE_HOMEKIT_MATTER)
    uint32_t profile = 2; // composite Matter node (light, closure, panel) plus native HAP fallback
#else
    uint32_t profile = 1; // native HAP regression image
#endif
#ifdef SUPRAMATIC_HCP_ULP
    uint32_t rtc_schema = 2; // CPU tickets in RTC FAST; RTC SLOW belongs to ULP.
#else
    uint32_t rtc_schema = 1;
#endif
#ifdef SUPRAMATIC_HCP_ULP
    uint32_t update_guard = 1; // Explicit retained-ULP development transaction family.
#else
    uint32_t update_guard = 0;
#endif
    uint32_t reserved{};
};
struct Descriptor {
    Identity     identity;
    Capabilities capabilities;
#ifdef SUPRAMATIC_HCP_ULP
    uint8_t ulp_contract[128] = HCP_ULP_CONTRACT_BYTES;
#endif
};
#ifdef SUPRAMATIC_HCP_ULP
static_assert(sizeof(Descriptor) == 224);
#else
static_assert(sizeof(Descriptor) == 96);
#endif
enum class ReleaseChannel : uint8_t { Development, Stable };
struct Version {
    std::array<uint16_t, 3> part{};
    bool                    valid{};
    ReleaseChannel          channel{};
};
inline Version version(std::string_view text) {
    Version out;
    if (text.size() >= 4 && text.substr(text.size() - 4) == "-dev")
        text.remove_suffix(4);
    else
        out.channel = ReleaseChannel::Stable;
    for (size_t i = 0; i < 3; ++i) {
        const auto dot = text.find('.');
        const auto n   = i == 2 ? text.size() : dot;
        if (n == std::string_view::npos || n == 0 || n > 5 || (n > 1 && text[0] == '0')) return {};
        uint32_t value = 0;
        for (size_t j = 0; j < n; ++j) {
            if (text[j] < '0' || text[j] > '9') return {};
            value = value * 10 + text[j] - '0';
        }
        if (value > 65535) return {};
        out.part[i] = static_cast<uint16_t>(value);
        if (i < 2)
            text.remove_prefix(n + 1);
        else if (dot != std::string_view::npos)
            return {};
    }
    out.valid = true;
    return out;
}
inline std::string_view field(const uint8_t* p, size_t n) {
    const auto* end = static_cast<const uint8_t*>(std::memchr(p, 0, n));
    return end ? std::string_view(reinterpret_cast<const char*>(p), end - p) : std::string_view{};
}
enum class UploadMode : uint8_t { Development, DisconnectedBench };
struct RollbackTarget {
    std::string_view version{};
    const uint8_t*   elf_sha256{}; // 32-byte app_elf_sha256 of the confirmed inactive slot.
};
inline const char* check_prefix(const uint8_t* data, size_t bytes, std::string_view running,
                                UploadMode mode = UploadMode::Development
#ifdef SUPRAMATIC_HCP_ULP
                                ,
                                const uint8_t* verified_resident = nullptr
#endif
                                ,
                                const RollbackTarget* rollback_target = nullptr) {
    if (bytes < app_prefix_bytes || data[0] != 0xE9 || data[12] != 9 || data[13] != 0 ||
        data[32] != 0x32 || data[33] != 0x54 || data[34] != 0xcd || data[35] != 0xab)
        return "Invalid ESP32-S3 application";
    if (field(data + 0x50, 32) != "supramatic-hcp-esp32") return "Foreign project";
    const auto candidate_version = field(data + 0x30, 32);
    const auto candidate = version(candidate_version), current = version(running);
    bool       rollback_allowed = false;
    if (rollback_target != nullptr && mode == UploadMode::Development && candidate.valid &&
        current.valid && candidate.channel == ReleaseChannel::Stable &&
        current.channel == ReleaseChannel::Stable && candidate.part < current.part &&
        rollback_target->elf_sha256 != nullptr) {
        const auto prev  = version(rollback_target->version);
        rollback_allowed = prev.valid && prev.channel == ReleaseChannel::Stable &&
                           candidate.part == prev.part &&
                           candidate_version == rollback_target->version &&
                           std::memcmp(data + 0xb0, rollback_target->elf_sha256, 32) == 0;
    }
    if (!candidate.valid || !current.valid || (!rollback_allowed && candidate.part <= current.part))
        return "Version must be newer";
    if (candidate.channel == ReleaseChannel::Development &&
        current.channel == ReleaseChannel::Stable)
        return "Stable firmware requires a stable update";
    if (mode == UploadMode::DisconnectedBench && candidate.channel == ReleaseChannel::Stable)
        return "Stable updates require explicit development update mode";
    Identity expected{};
    if (candidate.channel == ReleaseChannel::Stable) {
        const char stable[sizeof(expected.channel)] = "stable";
        std::memcpy(expected.channel, stable, sizeof(stable));
    }
    if (std::memcmp(data + 288, &expected, sizeof(expected)) != 0)
        return "Wrong board, channel or OTA schema";
    const Capabilities features{};
    if (std::memcmp(data + 352, &features, sizeof(features)) != 0)
        return "Wrong feature profile or retention ABI";
#ifdef SUPRAMATIC_HCP_ULP
    const uint8_t expected_ulp[128] = HCP_ULP_CONTRACT_BYTES;
    // A bridge binds the candidate to the exact verified active resident, even
    // when that resident differs from its cold-start fallback. No allow-any path.
    if (std::memcmp(data + 384, verified_resident ? verified_resident : expected_ulp,
                    sizeof(expected_ulp)) != 0)
        return "Wrong ULP binary or mailbox ABI";
#endif
    return nullptr;
}
struct Health {
    uint64_t sampled_ms{};
    bool     connected{}, hap_ready{}, storage_fault{}, wifi_pending{};
    uint32_t free_internal{}, largest_internal{}, owner_stack{};
};
inline bool bench_quiet(const GarageObservation& bus) { return !bus.garage.bus_seen; }
enum HealthIssue : uint32_t {
    WifiUnavailable     = 1U << 0,
    HapUnavailable      = 1U << 1,
    StorageFault        = 1U << 2,
    WifiTrial           = 1U << 3,
    OwnerStale          = 1U << 4,
    HeapReserve         = 1U << 5,
    LargestBlockReserve = 1U << 6,
    OwnerStackReserve   = 1U << 7,
    HcpUnavailable      = 1U << 8,
    HcpStale            = 1U << 9,
    HcpStackReserve     = 1U << 10,
    TicketInvalid       = 1U << 11,
    BusContact          = 1U << 12,
    HcpProtocol         = 1U << 13,
    UlpContinuity       = 1U << 14,
    SupervisionReserve  = 1U << 15,
};
// On ESP-IDF, <cstddef> includes sys/config.h -> sdkconfig.h, so CONFIG_SUPRAMATIC_MATTER_SETUP
// is defined in every translation unit of the homekit_matter profile. Permanent Matter + native
// HAP coexistence leaves ~80-85 KiB free internal heap and a 31,744-byte largest block in steady
// state, which is proven sufficient for streaming OTA and RSA-3072 verification.
#if defined(CONFIG_SUPRAMATIC_MATTER_SETUP) || defined(SUPRAMATIC_PROFILE_HOMEKIT_MATTER)
inline constexpr uint32_t heap_reserve_bytes = 48000;
// Once an HTTPS release stream is open, mbedTLS holds a 16 KiB dynamic RX record
// buffer (~16.7 KiB) until the record drains; keep a 32 KiB streaming floor above
// the 24 KiB post-close RSA verification floor without double-counting that buffer.
// With a 31,744-byte steady-state largest block, that single ~16.7 KiB RX record
// splits the largest block to ~15 KiB (or ~11 KiB if overlapping with HTTP header
// setup), so open HTTPS streams enforce an 8 KiB contiguous floor matching the
// healthy supervisor block floor while pre-open checks still require 48 KiB / 16 KiB.
inline constexpr uint32_t stream_heap_reserve_bytes          = 32000;
inline constexpr uint32_t largest_block_reserve_bytes        = 16000;
inline constexpr uint32_t stream_largest_block_reserve_bytes = 8192;
#else
inline constexpr uint32_t heap_reserve_bytes                 = 96000;
inline constexpr uint32_t stream_heap_reserve_bytes          = 96000;
inline constexpr uint32_t largest_block_reserve_bytes        = 64000;
inline constexpr uint32_t stream_largest_block_reserve_bytes = 64000;
#endif
inline constexpr uint32_t validation_heap_reserve_bytes  = 24U * 1024U; // 24 KiB
inline constexpr uint32_t validation_largest_block_bytes = 12U * 1024U; // 12 KiB
inline constexpr unsigned validation_stable_samples      = 2;
inline constexpr uint32_t http_min_largest_block_bytes   = 6144;
inline constexpr uint32_t ota_quiesce_max_cycles         = 3600;

struct OtaQuiesceState {
    uint32_t held{};
};

inline bool ota_quiesce_step(OtaQuiesceState& state, bool active) {
    if (!active) {
        state.held = 0;
        return false;
    }
    if (state.held >= ota_quiesce_max_cycles) return false;
    ++state.held;
    return true;
}

inline bool ota_quiesce_exhausted(const OtaQuiesceState& state, bool active) {
    return active && state.held >= ota_quiesce_max_cycles;
}

inline bool headroom_ok(uint32_t free_bytes, uint32_t largest_bytes, uint32_t min_free,
                        uint32_t min_largest) {
    return free_bytes >= min_free && largest_bytes >= min_largest;
}

inline unsigned headroom_streak_next(unsigned streak, unsigned target, uint32_t free_bytes,
                                     uint32_t largest_bytes, uint32_t min_free,
                                     uint32_t min_largest) {
    if (!headroom_ok(free_bytes, largest_bytes, min_free, min_largest)) return 0;
    return streak < target ? streak + 1 : streak;
}

inline bool http_route_exempt_from_heap_shedding(std::string_view uri, bool is_post) {
    if (!is_post) {
        return uri == "/ota/status" || uri == "/ota/stable/status" || uri == "/session" ||
               uri == "/debug/ulp" || uri == "/debug/ulp/flash" || uri == "/debug/ulp/migration";
    }
    return uri == "/ota" || uri == "/ota/stable/check" || uri == "/ota/stable/install" ||
           uri == "/ota/recover" || uri == "/ota/pause-probe" || uri == "/debug/ulp/restart" ||
           uri == "/debug/ulp/flash" || uri == "/debug/ulp/migration";
}

inline bool http_route_allowed_during_transfer(std::string_view uri, bool is_post) {
    if (is_post) return false;
    return uri == "/ota/status" || uri == "/ota/stable/status" || uri == "/debug/ulp" ||
           uri == "/debug/ulp/flash" || uri == "/debug/ulp/migration";
}

inline bool ulp_resident_ready(const GarageObservation& bus) {
    const auto& u = bus.transport.ulp;
    return u.enabled && u.verified_at_boot && u.cookie && u.entries == 1 && u.bit_cycles >= 200 &&
           u.bit_cycles <= 500 && !u.pin_faults && !u.stack_faults && !u.rx_timing_errors &&
           !u.tx_timing_errors && !bus.transport.rx_driver_errors && !bus.transport.tx_errors;
}
inline uint32_t health_issues(const Health& h, const GarageObservation& bus, uint64_t now_us,
                              uint32_t min_free               = heap_reserve_bytes,
                              uint32_t min_largest            = largest_block_reserve_bytes,
                              bool     allow_disconnected_ulp = false) {
    const auto now = now_us / 1000;
    uint32_t   issues{};
    if (!h.connected) issues |= WifiUnavailable;
    if (!h.hap_ready) issues |= HapUnavailable;
    if (h.storage_fault) issues |= StorageFault;
    if (h.wifi_pending) issues |= WifiTrial;
    if (now < h.sampled_ms || now - h.sampled_ms > 500) issues |= OwnerStale;
    if (h.free_internal < min_free) issues |= HeapReserve;
    if (h.largest_internal < min_largest) issues |= LargestBlockReserve;
    if (h.owner_stack < 4096) issues |= OwnerStackReserve;
    if (!bus.responder_ready && !(allow_disconnected_ulp && ulp_resident_ready(bus)))
        issues |= HcpUnavailable;
    if (!observation_fresh(true, bus.published_us, now_us, bus_worker_max_age_us))
        issues |= HcpStale;
    if (bus.stack_free_bytes < 1024) issues |= HcpStackReserve;
    return issues;
}
inline bool healthy(const Health& h, const GarageObservation& bus, uint64_t now_us,
                    uint32_t min_free               = heap_reserve_bytes,
                    uint32_t min_largest            = largest_block_reserve_bytes,
                    bool     allow_disconnected_ulp = false) {
    return health_issues(h, bus, now_us, min_free, min_largest, allow_disconnected_ulp) == 0;
}
// A live-drive update must retain valid traffic and reply progress, not just a task heartbeat.
struct ProtocolWatch {
    uint32_t polls{}, replies{};
    uint64_t progressed_us{};
    bool     seen{};
    bool     observe(const GarageObservation& bus, uint64_t now_us) {
        const auto& u = bus.transport.ulp;
        if (u.enabled) {
            progressed_us = u.last_status_us;
            seen          = progressed_us != 0;
        } else if (bus.counters.status_polls != polls && bus.transport.replies != replies) {
            polls         = bus.counters.status_polls;
            replies       = bus.transport.replies;
            progressed_us = now_us;
            seen          = true;
        }
        const auto& s = bus.garage;
        return seen && observation_fresh(true, progressed_us, now_us, bus_max_age_us) &&
               bus_contact_fresh(bus, now_us) && state_fresh(s, now_us, bus_max_age_us) &&
               s.state != DoorState::Unknown &&
               observation_fresh(s.actuator_error_valid, s.last_error_us, now_us, bus_max_age_us);
    }
};
struct Probation {
    uint64_t started_ms{}, healthy_since{};
    bool     tracking{};
    uint64_t last_sample_ms{};
    enum class Decision { Wait, Confirm, Rollback };
    // A transient contiguous-block allocation is not a service failure. The full
    // upload reserve is still required at confirmation; it cannot extend the deadline.
    Decision step(uint64_t now, bool good, bool confirmation_ready = true) {
        if (now < started_ms || now - started_ms >= 60000) return Decision::Rollback;
        if (!good) {
            tracking = false;
            return Decision::Wait;
        }
        if (tracking && (now < last_sample_ms || now - last_sample_ms > 500)) tracking = false;
        last_sample_ms = now;
        if (!tracking) {
            healthy_since = now;
            tracking      = true;
        }
        return now - healthy_since >= 30000 && confirmation_ready ? Decision::Confirm
                                                                  : Decision::Wait;
    }
};
} // namespace supramatic::ota
