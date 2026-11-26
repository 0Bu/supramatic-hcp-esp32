// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <stddef.h>
#include "restart_proof.h"

// Main-CPU-only ABI. The ULP binary and its mailbox remain unchanged.
#define POC_OWNER_MAGIC 0x554C5032U
#define POC_OWNER_SCHEMA 2U
#define POC_SCRATCH_START 0x780000U
#define POC_SCRATCH_SIZE 0x80000U
#define POC_SCRATCH_CHUNK 4096U
#define POC_SCRATCH_PASSES 8U
enum : uint32_t { Idle, Running, Passed, Failed, Hcp };
struct poc_handoff {
    uint32_t             nonce, pending, pass, generation;
    uint8_t              from_elf[32], to_elf[32];
    poc_restart_snapshot before, after;
};
struct poc_scratch {
    uint32_t   nonce, state, written, verified, erased, restored;
    poc_report before, after;
};
struct poc_owner_state {
    uint32_t   magic, schema, cookie, phase, completed, failures, pending, gap_limit, bit_cycles;
    uint8_t    contract[32], elf[32];
    uint32_t   generation;
    poc_report before;
    uint32_t   trial_nonce;
    poc_restart_receipt receipts[POC_REQUIRED_RESTARTS];
    poc_handoff         handoff;
    poc_scratch         scratch;
    uint32_t            check;
};
static_assert(sizeof(poc_owner_state) <= 2048 - 64);
static inline uint32_t poc_owner_checksum(const poc_owner_state& g) {
    const auto* p = reinterpret_cast<const uint8_t*>(&g);
    uint32_t    h = 2166136261U;
    for (size_t i = 0; i < offsetof(poc_owner_state, check); ++i) h = (h ^ p[i]) * 16777619U;
    return h;
}
static inline bool poc_owner_valid(const poc_owner_state& g, const uint8_t* contract) {
    return g.magic == POC_OWNER_MAGIC && g.schema == POC_OWNER_SCHEMA &&
           g.check == poc_owner_checksum(g) && g.cookie && g.generation && g.phase <= Hcp &&
           !memcmp(g.contract, contract, 32);
}
// Explicit offline image handoff: a checksum is corruption detection, not a MAC.
// The signed consumer embeds the expected binary/ABI identity and exact ELF target.
static inline bool poc_handoff_valid(const poc_handoff& h, const uint8_t* current,
                                     const uint8_t* target, uint32_t generation) {
    return h.nonce && h.pending == 1 && !h.pass && h.generation == generation &&
           memcmp(current, target, 32) && !memcmp(h.from_elf, current, 32) &&
           !memcmp(h.to_elf, target, 32);
}
static inline bool poc_handoff_survived(const poc_restart_snapshot& a,
                                        const poc_restart_snapshot& b, uint32_t cookie,
                                        uint32_t limit, uint32_t ticks_per_second) {
    const uint32_t ticks = b.rtc_ticks - a.rtc_ticks, samples = b.samples - a.samples;
    return cookie && limit && ticks_per_second && ticks_per_second < 1000000 &&
           a.magic == POC_MAGIC && b.magic == POC_MAGIC && a.cookie == cookie &&
           b.cookie == cookie && a.entries == 1 && b.entries == 1 && !a.hcp_enabled &&
           !b.hcp_enabled && !a.pin_faults && !b.pin_faults && !a.stack_faults && !b.stack_faults &&
           a.max_rtc_gap <= b.max_rtc_gap && b.max_rtc_gap <= limit && samples > 20 &&
           samples < 1000000 && ticks && ticks < ticks_per_second * 180U;
}
static inline bool poc_hcp_clean(const poc_report& r, uint32_t cookie) {
    return r.magic == POC_MAGIC && r.cookie == cookie && r.entries == 1 && r.hcp_enabled == 1 &&
           r.rtu_started == 1 && !r.pin_faults && !r.stack_faults && !r.crc_errors &&
           !r.malformed && !r.overflows && !r.parity_errors && !r.framing_errors &&
           !r.timing_errors && !r.rx_timing_errors && !r.tx_timing_errors && !r.unsupported_frames;
}
static inline bool poc_hcp_continuity(const poc_report& a, const poc_report& b, uint32_t cookie,
                                      uint32_t gap_limit) {
    const uint32_t allowance =
        a.hcp_max_gap_ticks / 2U > gap_limit ? a.hcp_max_gap_ticks / 2U : gap_limit;
    return poc_hcp_clean(a, cookie) && poc_hcp_clean(b, cookie) && a.gap_epoch == b.gap_epoch &&
           a.startup_frames == b.startup_frames && a.hcp_max_gap_ticks &&
           b.hcp_max_gap_ticks >= a.hcp_max_gap_ticks &&
           b.hcp_max_gap_ticks - a.hcp_max_gap_ticks <= allowance &&
           b.status_replies >= a.status_replies && b.replies >= a.replies && b.polls >= a.polls &&
           b.rx_bytes >= a.rx_bytes;
}
