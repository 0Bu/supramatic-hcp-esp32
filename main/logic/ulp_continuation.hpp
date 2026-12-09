// SPDX-License-Identifier: MIT
#pragma once
#include "ulp_flash_probe.hpp"
#include "../ulp/restart.hpp"
namespace supramatic::ulp::continuation {
enum State : uint32_t {
    Empty,
    Receiving,
    Selected,
    Probation,
    Confirmed,
    Failed,
    Retryable,
    CommitReady,
    Cancelling
};
// HP-only transaction state, separate from the unchanged LP/owner ABI.
struct Receipt {
    uint32_t magic, state, cookie, nonce;
    uint8_t  from[32], to[32], root[32], contract[128];
    uint32_t root_check, root_nonce, gap, scans, polls, replies, bit_cycles, epoch;
    uint32_t check;
};
static_assert(sizeof(Receipt) == 276 && std::is_trivial<Receipt>::value);
inline uint32_t checksum(const Receipt& r) {
    uint32_t    h = 2166136261U;
    const auto* p = reinterpret_cast<const uint8_t*>(&r);
    for (size_t i = 0; i < offsetof(Receipt, check); ++i) h = (h ^ p[i]) * 16777619U;
    return h;
}
inline constexpr uint32_t live_magic         = 0x55434f31;
inline constexpr uint32_t disconnected_magic = 0x55434431;
inline bool               valid(const Receipt& r) {
    return r.magic == live_magic && r.nonce && r.cookie && r.state >= Receiving &&
           r.state <= Cancelling && r.check == checksum(r);
}
inline bool disconnected_valid(const Receipt& r) {
    return r.magic == disconnected_magic && r.nonce && r.cookie && r.state >= Receiving &&
           r.state <= Cancelling && r.check == checksum(r);
}
inline bool any_valid(const Receipt& r) { return valid(r) || disconnected_valid(r); }
inline bool passed(const flash::Receipt& f, const uint8_t* elf, uint32_t cookie) {
    return flash::valid(f) && f.state == flash::Passed && !f.error && f.restored &&
           f.pass == flash::passes && f.written == flash::bytes * flash::passes &&
           f.verified == f.written && f.erased == f.written && f.cookie == cookie &&
           !std::memcmp(f.elf, elf, 32);
}
inline bool live(const GarageObservation& o, uint64_t now, uint32_t crc_count = 0) {
    const auto& u = o.transport.ulp;
    return restart_ready(o, now, crc_count) && !o.counters.malformed_frames &&
           !o.counters.exceptions && !o.counters.output_too_small && !o.transport.fifo_overflows &&
           !o.transport.buffer_full && !o.transport.breaks && !o.transport.event_drops &&
           u.rx_max_late < u.bit_cycles / 3 && u.tx_max_late < u.bit_cycles / 3;
}
inline bool root_valid(const Receipt& r, const flash::Receipt& f, const uint8_t* contract) {
    return valid(r) && !std::memcmp(r.contract, contract, 128) && passed(f, r.root, r.cookie) &&
           f.nonce == r.root_nonce && f.check == r.root_check;
}
inline bool source(const Receipt& r, const flash::Receipt& f, const RestartReceipt& restart,
                   const uint8_t* elf, const uint8_t* contract, const GarageObservation& o,
                   uint64_t now, uint32_t crc_count = 0) {
    if (!live(o, now, crc_count)) return false;
    if (r.magic == live_magic) {
        const bool current = (r.state == Confirmed && !std::memcmp(r.to, elf, 32)) ||
                             (r.state == Retryable && !std::memcmp(r.from, elf, 32));
        return root_valid(r, f, contract) && current && r.cookie == o.transport.ulp.cookie &&
               r.scans == o.counters.scan_polls && r.bit_cycles == o.transport.ulp.bit_cycles;
    }
    return r.magic == 0 && passed(f, elf, o.transport.ulp.cookie) && restart_valid(restart, elf) &&
           restart.cookie == o.transport.ulp.cookie && f.scans == o.counters.scan_polls;
}
inline bool disconnected_continuity_intact(const Receipt& r, const uint8_t* elf,
                                           const uint8_t* contract, const GarageObservation& o,
                                           uint64_t now) {
    const auto& u = o.transport.ulp;
    const bool  sender =
        (r.state == Receiving || r.state == Selected) && !std::memcmp(r.from, elf, 32);
    const bool candidate =
        (r.state == Probation || r.state == CommitReady) && !std::memcmp(r.to, elf, 32);
    return disconnected_valid(r) && !std::memcmp(r.contract, contract, 128) &&
           (sender || candidate) && resident_intact(o, now) && bus_absent(o, now) &&
           u.cookie == r.cookie && u.bit_cycles == r.bit_cycles &&
           o.counters.accepted_requests == r.root_check && o.counters.scan_polls == r.scans &&
           o.counters.status_polls == r.polls && o.transport.replies == r.replies;
}
// Controlled HP fault-recovery restarts reboot the already-confirmed image while the ULP
// coprocessor keeps answering HCP2 status polls neutrally. They never write flash or change
// boot selection, so they require healthy live ULP continuity and an idle/terminal receipt
// (from either a live or previously disconnected OTA) rather than scratch-flash OTA upload proofs.
inline bool fault_recovery_receipt(const Receipt& r) {
    if (r.magic == 0) return true;
    return (r.magic == live_magic || r.magic == disconnected_magic) && r.check == checksum(r) &&
           (r.state == Confirmed || r.state == Failed || r.state == Retryable);
}
inline bool fault_recovery(const Receipt& r, const GarageObservation& o, uint64_t now,
                           uint32_t crc_count = 0) {
    return live(o, now, crc_count) && fault_recovery_receipt(r);
}
inline bool continuity_intact(const Receipt& r, const flash::Receipt& f, const uint8_t* elf,
                              const uint8_t* contract, const GarageObservation& o, uint64_t now,
                              uint32_t crc_count = 0) {
    const auto& u      = o.transport.ulp;
    const bool  sender = (r.state == Receiving || r.state == Selected) &&
                        !std::memcmp(r.from, elf, 32) && u.control_epoch == r.epoch;
    const bool candidate = (r.state == Probation || r.state == CommitReady) &&
                           !std::memcmp(r.to, elf, 32) && u.control_epoch != r.epoch;
    return root_valid(r, f, contract) && (sender || candidate) && o.responder_ready &&
           observation_fresh(true, o.published_us, now, bus_worker_max_age_us) &&
           o.counters.status_polls >= r.polls && o.counters.status_polls > 0 &&
           o.transport.replies >= r.replies &&
           !(o.garage.state_valid && door_moving(o.garage.state)) && u.enabled &&
           u.verified_at_boot && u.inhibited && u.cookie == r.cookie && u.entries == 1 &&
           u.control_epoch && u.bit_cycles == r.bit_cycles && u.bit_cycles >= 200 &&
           u.bit_cycles <= 500 && !u.pin_faults && !u.stack_faults && !u.rx_timing_errors &&
           !u.tx_timing_errors && !o.transport.rx_overflows && !o.transport.parity_errors &&
           !o.transport.frame_errors && !o.transport.rx_driver_errors && !o.transport.tx_errors &&
           !o.counters.malformed_frames && !o.counters.exceptions && !o.counters.output_too_small &&
           !o.transport.fifo_overflows && !o.transport.buffer_full && !o.transport.breaks &&
           !o.transport.event_drops && u.rx_max_late < u.bit_cycles / 3 &&
           u.tx_max_late < u.bit_cycles / 3 && o.counters.crc_errors == crc_count &&
           crc_count != UINT32_MAX && o.counters.scan_polls == r.scans &&
           u.max_status_gap_ticks == r.gap;
}
enum class ContinuityState : uint8_t { Lost, AwaitingFirstStatus, Held };
inline ContinuityState continuity_state(const Receipt& r, const flash::Receipt& f,
                                        const uint8_t* elf, const uint8_t* contract,
                                        const GarageObservation& o, uint64_t now,
                                        uint32_t crc_count = 0) {
    if (!continuity_intact(r, f, elf, contract, o, now, crc_count)) return ContinuityState::Lost;
    if (live(o, now, crc_count)) return ContinuityState::Held;
    if (r.state == Probation && o.transport.ulp.last_status_us == 0)
        return ContinuityState::AwaitingFirstStatus;
    return ContinuityState::Lost;
}
inline bool held(const Receipt& r, const flash::Receipt& f, const uint8_t* elf,
                 const uint8_t* contract, const GarageObservation& o, uint64_t now,
                 uint32_t crc_count = 0) {
    return continuity_state(r, f, elf, contract, o, now, crc_count) == ContinuityState::Held;
}
inline bool awaiting_first_status(const Receipt& r, const flash::Receipt& f, const uint8_t* elf,
                                  const uint8_t* contract, const GarageObservation& o, uint64_t now,
                                  uint32_t crc_count = 0) {
    return continuity_state(r, f, elf, contract, o, now, crc_count) ==
           ContinuityState::AwaitingFirstStatus;
}
} // namespace supramatic::ulp::continuation
