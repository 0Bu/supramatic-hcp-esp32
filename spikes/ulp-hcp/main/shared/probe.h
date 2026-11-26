// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <stdint.h>
#define POC_MAGIC 0x554C5031UL
#define POC_ARM 0x48435032UL
#define POC_REQUIRED_RESTARTS 5U
#define POC_RX_GPIO 5U
#define POC_TX_GPIO 6U
#define POC_RESERVE_BYTES 6144U
#define POC_RX_FRAME 1U
#define POC_RX_PARITY 2U
#define POC_RX_FRAMING 4U
#define POC_RX_TIMING 8U
#define POC_RX_OVERFLOW 16U
#define POC_RX_CRC 32U
#define POC_RX_MALFORMED 64U
#define POC_RX_ERROR_MASK 126U
#define POC_POLL_NONE 0U
#define POC_POLL_SCAN 1U
#define POC_POLL_STATUS 2U
#define POC_TRACE_STARTS 32U

// One producer per region. Report sequence protects multiword reads across CPUs.
typedef struct {
    uint32_t sequence, magic, cookie, entries, samples;
    uint32_t cycles, rtc_ticks, max_cycle_gap, max_rtc_gap, pin_faults, stack_faults;
    uint32_t hcp_enabled, rx_bytes, frames, broadcasts, polls, replies;
    uint32_t crc_errors, malformed, overflows, parity_errors, framing_errors;
    uint32_t timing_errors, max_late_cycles, last_frame_bytes, hcp_max_gap_ticks;
    uint32_t foreign_frames, unsupported_frames;
    uint32_t scan_replies, status_replies, gap_epoch;
    uint32_t startup_frames, rtu_started;
    uint32_t rx_timing_errors, tx_timing_errors, rx_max_late_cycles, tx_max_late_cycles;
} poc_report;
typedef struct {
    uint32_t ticks, valid;
} poc_gap_tracker;

// RX counts late symbols; TX counts late edges. Zero remains the admission rule.
static inline void poc_record_timing(poc_report* report, unsigned tx, uint32_t maximum,
                                     uint32_t violations) {
    if (maximum > report->max_late_cycles) report->max_late_cycles = maximum;
    report->timing_errors += violations;
    if (tx) {
        report->tx_timing_errors += violations;
        if (maximum > report->tx_max_late_cycles) report->tx_max_late_cycles = maximum;
    } else {
        report->rx_timing_errors += violations;
        if (maximum > report->rx_max_late_cycles) report->rx_max_late_cycles = maximum;
    }
}

static inline uint16_t poc_tx_symbol(uint8_t byte) {
    unsigned parity = byte ^ (byte >> 4U);
    parity ^= parity >> 2U;
    parity ^= parity >> 1U;
    return (uint16_t)((byte << 1U) | ((parity & 1U) << 9U) | (1U << 10U));
}

// Discovery waits start a new timing epoch; error counters are never cleared.
static inline void poc_observe_gap(poc_report* report, poc_gap_tracker* previous, uint32_t ticks,
                                   unsigned kind) {
    if (kind == POC_POLL_SCAN) {
        ++report->scan_replies;
        ++report->gap_epoch;
        report->hcp_max_gap_ticks = 0;
        previous->valid           = 0;
    } else if (kind == POC_POLL_STATUS) {
        ++report->status_replies;
        if (previous->valid) {
            const uint32_t gap = ticks - previous->ticks;
            if (gap > report->hcp_max_gap_ticks) report->hcp_max_gap_ticks = gap;
        }
        previous->ticks = ticks;
        previous->valid = 1;
    }
}
typedef struct {
    uint32_t sequence, bytes, residue, words[64];
} poc_crc_trace;
typedef struct {
    uint32_t sequence, bytes, captured, frame_index, rtu_before;
    uint32_t bit_cycles, gap_cycles, classified_cycle, starts[POC_TRACE_STARTS];
} poc_rx_trace;
typedef struct {
    uint32_t      cookie, arm_token, bit_cycles, gap_cycles;
    poc_report    report;
    uint32_t      rx_diag;
    poc_crc_trace first_crc;
    poc_crc_trace first_startup;
    poc_rx_trace  first_crc_rx;
    poc_rx_trace  first_startup_rx;
} poc_shared;

// A separate, immutable one-shot trace remains readable without a valid reply.
// Only the ULP writes it. Compiler barriers avoid the S3 ULP's trapping FENCE.
static inline void poc_capture_trace(volatile poc_crc_trace* trace, const uint8_t* frame,
                                     uint32_t bytes, uint32_t residue) {
    if (trace->sequence || !frame || bytes < 4 || bytes > 256) return;
    trace->sequence = 1;
    __asm__ volatile("" ::: "memory");
    trace->bytes   = bytes;
    trace->residue = residue;
    for (unsigned i = 0; i < (bytes + 3) / 4; ++i) {
        uint32_t word = 0;
        for (unsigned j = 0; j < 4 && 4 * i + j < bytes; ++j)
            word |= (uint32_t)frame[4 * i + j] << (8 * j);
        trace->words[i] = word;
    }
    __asm__ volatile("" ::: "memory");
    trace->sequence = 2;
}
static inline void poc_capture_crc(volatile poc_crc_trace* trace, const uint8_t* frame,
                                   uint32_t bytes, uint32_t residue) {
    if (residue) poc_capture_trace(trace, frame, bytes, residue);
}

// Capture start-edge observations, not an independently measured waveform.
// uint32_t subtraction recovers intervals across the ULP cycle-counter wrap.
static inline void poc_capture_rx(volatile poc_rx_trace* trace, const uint32_t* starts,
                                  uint32_t bytes, uint32_t frame_index, uint32_t rtu_before,
                                  uint32_t bit_cycles, uint32_t gap_cycles,
                                  uint32_t classified_cycle) {
    if (trace->sequence || !starts || bytes < 4 || bytes > 256) return;
    trace->sequence = 1;
    __asm__ volatile("" ::: "memory");
    trace->bytes            = bytes;
    trace->captured         = bytes < POC_TRACE_STARTS ? bytes : POC_TRACE_STARTS;
    trace->frame_index      = frame_index;
    trace->rtu_before       = rtu_before;
    trace->bit_cycles       = bit_cycles;
    trace->gap_cycles       = gap_cycles;
    trace->classified_cycle = classified_cycle;
    for (unsigned i = 0; i < trace->captured; ++i) trace->starts[i] = starts[i];
    __asm__ volatile("" ::: "memory");
    trace->sequence = 2;
}

static inline int poc_survived(const poc_report* before, const poc_report* after, uint32_t cookie,
                               uint32_t max_gap_ticks) {
    return before->magic == POC_MAGIC && after->magic == POC_MAGIC && before->cookie == cookie &&
           after->cookie == cookie && before->entries == 1 && after->entries == 1 &&
           (uint32_t)(after->samples - before->samples) > 20 &&
           (uint32_t)(after->samples - before->samples) < 1000000U &&
           (uint32_t)(after->rtc_ticks - before->rtc_ticks) > 0 &&
           (uint32_t)(after->rtc_ticks - before->rtc_ticks) < 2000000U &&
           after->max_rtc_gap <= max_gap_ticks && after->pin_faults == 0 &&
           after->stack_faults == 0 && after->hcp_enabled == 0;
}
static inline int poc_can_arm(uint32_t completed, uint32_t failures, const poc_report* report) {
    return completed == POC_REQUIRED_RESTARTS && failures == 0 && report->magic == POC_MAGIC &&
           report->entries == 1 && report->pin_faults == 0 && report->stack_faults == 0 &&
           report->hcp_enabled == 0;
}
