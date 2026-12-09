// SPDX-License-Identifier: MIT
#pragma once
#include "../logic/garage_commands.hpp"
#include <cstddef>
#include <cstring>
namespace supramatic::ulp {
struct RestartReceipt {
    uint32_t magic, nonce, cookie;
    uint8_t  elf[32];
    uint32_t check;
};
static_assert(sizeof(RestartReceipt) == 48);
inline uint32_t restart_check(const RestartReceipt& r) {
    const auto* p = reinterpret_cast<const uint8_t*>(&r);
    uint32_t    h = 2166136261U;
    for (size_t i = 0; i < offsetof(RestartReceipt, check); ++i) h = (h ^ p[i]) * 16777619U;
    return h;
}
inline bool restart_valid(const RestartReceipt& r, const uint8_t* elf) {
    return r.magic == 0x55525031 && r.nonce && r.cookie && r.check == restart_check(r) &&
           !std::memcmp(r.elf, elf, sizeof(r.elf));
}
// The deployed records keep their layout. These separate, checksummed tags
// bind the observed counter to each new restart or upload transaction.
struct CrcWatermark {
    static constexpr uint32_t tag = 0x55435231;
    uint32_t                  magic, cookie, nonce, count, check;
};
struct OtaWatermarks {
    CrcWatermark restart, upload;
};
static_assert(sizeof(OtaWatermarks) == 40);
inline uint32_t watermark_check(const CrcWatermark& r) {
    const auto* p = reinterpret_cast<const uint8_t*>(&r);
    uint32_t    h = 2166136261U;
    for (size_t i = 0; i < offsetof(CrcWatermark, check); ++i) h = (h ^ p[i]) * 16777619U;
    return h;
}
inline CrcWatermark watermark(uint32_t cookie, uint32_t nonce, uint32_t count) {
    CrcWatermark r{CrcWatermark::tag, cookie, nonce, count, 0};
    r.check = watermark_check(r);
    return r;
}
inline bool watermark_matches(const CrcWatermark& r, uint32_t cookie, uint32_t nonce,
                              uint32_t count) {
    if (r.magic != CrcWatermark::tag) return count == 0; // Legacy sender required absolute zero.
    return r.check == watermark_check(r) && r.cookie == cookie && r.nonce == nonce &&
           r.count == count && count != UINT32_MAX;
}
inline constexpr uint64_t disconnected_quiet_us = 5'000'000;
inline bool               resident_intact(const GarageObservation& o, uint64_t now) {
    const auto& u = o.transport.ulp;
    return observation_fresh(true, o.published_us, now, bus_worker_max_age_us) && u.enabled &&
           u.verified_at_boot && u.cookie && u.entries == 1 && u.bit_cycles >= 200 &&
           u.bit_cycles <= 500 && !u.pin_faults && !u.stack_faults && !u.rx_timing_errors &&
           !u.tx_timing_errors && !o.transport.rx_driver_errors && !o.transport.tx_errors &&
           !o.transport.fifo_overflows && !o.transport.buffer_full && !o.transport.event_drops;
}
inline bool bus_absent(const GarageObservation& o, uint64_t now) {
    return !bus_contact_fresh(o, now) && o.transport.ulp.last_status_us == 0;
}
inline bool cold_disconnected(const GarageObservation& o, uint64_t now) {
    return resident_intact(o, now) && bus_absent(o, now) && !o.garage.bus_seen &&
           !o.counters.accepted_requests && !o.counters.status_polls && !o.counters.scan_polls &&
           !o.transport.replies && now >= disconnected_quiet_us;
}
inline bool restart_ready(const GarageObservation& o, uint64_t now, uint32_t crc_count = 0) {
    const auto& u = o.transport.ulp;
    return bus_contact_fresh(o, now) && o.counters.status_polls &&
           observation_fresh(u.last_status_us != 0, u.last_status_us, now, bus_max_age_us) &&
           motion_feedback_valid(o.garage, now) && !door_moving(o.garage.state) && u.enabled &&
           u.verified_at_boot && u.cookie && u.entries == 1 && u.control_epoch &&
           u.bit_cycles >= 200 && u.bit_cycles <= 500 && !u.pin_faults && !u.stack_faults &&
           !u.rx_timing_errors && !u.tx_timing_errors && !o.transport.rx_overflows &&
           !o.transport.parity_errors && !o.transport.frame_errors &&
           !o.transport.rx_driver_errors && !o.transport.tx_errors &&
           o.counters.crc_errors == crc_count && crc_count != UINT32_MAX;
}
} // namespace supramatic::ulp
extern "C" supramatic::ulp::OtaWatermarks hcp_ulp_ota_watermarks;
