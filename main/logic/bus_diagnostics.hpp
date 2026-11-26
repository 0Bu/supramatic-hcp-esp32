// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstdint>
#include "hcp_pause.hpp"

namespace supramatic {
// HP-only diagnostics, active only while Syslog is configured. These fields
// never enter the retained LP ABI or alter readiness and freshness decisions.
struct UlpReportSampling {
    uint32_t reads{}, failures{}, failure_streak{}, age_us{};
    bool     enabled{};
    void     reset(bool active) {
        *this   = {};
        enabled = active;
    }
    void sample(bool coherent, uint64_t age) {
        if (!enabled) return;
        if (reads != UINT32_MAX) ++reads;
        if (!coherent && failures != UINT32_MAX) ++failures;
        if (coherent)
            failure_streak = 0;
        else if (failure_streak != UINT32_MAX)
            ++failure_streak;
        age_us = age > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(age);
    }
};
struct UlpDiagnostics {
    bool     enabled{}, verified_at_boot{};
    uint32_t cookie{}, entries{}, bit_cycles{}, rx_max_late{}, tx_max_late{};
    uint32_t pin_faults{}, stack_faults{}, rx_timing_errors{}, tx_timing_errors{};
    uint32_t control_epoch{}, control_sequence{}, inhibited{}, max_status_gap_ticks{};
    uint32_t startup_error{}, calibration_hz{};
    uint32_t verify_stage{}, verify_words{}, first_word{}, peer_first_word{};
    int32_t  verify_sdk_error{}, peer_error{};
    uint8_t  code_sha[32]{};
    uint32_t startup_frame_bytes{};
    bool     cold_start{};
    uint32_t code_verify_us{};
    uint64_t arm_published_uptime_us{}, attach_ready_uptime_us{}, first_reply_observed_uptime_us{};
    uint64_t last_status_us{}; // HP monotonic time of a matching LP reply
    UlpReportSampling report_sampling{};
};
struct BusDiagnostics {
    hcp::PauseReport pause{};
    uint32_t         rx_bytes{};
    uint32_t         rx_overflows{};
    uint32_t         rx_driver_errors{};
    uint32_t         tx_errors{};
    uint32_t         fifo_overflows{}, buffer_full{}, parity_errors{}, frame_errors{}, breaks{};
    uint32_t         event_drops{}, log_drops{}, expired_intents{};
    uint16_t         last_transfer_size{};
    uint64_t         last_transfer_us{};
    uint8_t          last_transfer[64]{};
    uint16_t         last_frame_size{};
    uint8_t          last_frame_header[8]{};
    uint32_t         replies{}; // UART accepted the bytes, not physical execution acknowledgement
    uint64_t         max_observed_turnaround_us{}; // software silence, not wire latency
    UlpDiagnostics   ulp{};
    uint16_t         first_error_size{};
    bool             first_error_time_valid{};
    uint8_t          first_error_kind{}; // 0: absent/legacy CRC default, 1: CRC, 2: bootstrap
    uint64_t         first_error_us{};
    uint8_t          first_error[64]{};
    uint16_t         first_error_start_deltas[31]{};
    uint8_t          first_error_trace_count{};
    uint16_t         first_error_trace_quantum{1};
    uint32_t         first_error_idle_cycles{};
};
namespace hcp {
struct Counters {
    uint32_t accepted_requests{};
    uint32_t broadcasts{};
    uint32_t scan_polls{};
    uint32_t status_polls{};
    uint32_t empty_polls{};
    uint32_t replies{}; // generated replies, not proof of physical UART delivery
    uint32_t exceptions{};
    uint32_t malformed_frames{};
    uint32_t crc_errors{};
    uint32_t foreign_frames{};
    uint32_t output_too_small{};
};
} // namespace hcp
} // namespace supramatic
