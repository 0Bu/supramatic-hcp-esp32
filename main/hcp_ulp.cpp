// SPDX-License-Identifier: MIT
#include "hcp_ulp.hpp"
#include "ulp/owner.hpp"
#include "ulp/calibration.hpp"
#include "ulp/verification.hpp"
#include "ulp/rx_trace.hpp"
#include "ulp/resident_image.hpp"
#include "ulp/migration.hpp"
#include "logic/ulp_continuation.hpp"
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
#include "hcp_ulp_migration.hpp"
#include "ulp_candidate_contract.h"
#endif
#include "ulp_hcp.h"
#include "ulp_product_contract.h"
#include "ulp_riscv.h"
#include "esp_attr.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_ipc.h"
#include "esp_private/rtc_clk.h"
#include "esp_private/esp_clk.h"
#include "soc/rtc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include <cstring>
#include <atomic>

extern const uint8_t ulp_binary_start[] asm("_binary_ulp_hcp_bin_start");
extern const uint8_t ulp_binary_end[] asm("_binary_ulp_hcp_bin_end");
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
extern const uint8_t resident_binary_start[] asm("_binary_ulp_resident_bin_start");
extern const uint8_t resident_binary_end[] asm("_binary_ulp_resident_bin_end");
#endif
extern "C" const supramatic::ulp::Contract hcp_ulp_contract = HCP_ULP_CONTRACT;
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
extern "C" const uint32_t hcp_ulp_target_intents           = HCP_ULP_RESIDENT_TARGET_INTENTS;
extern "C" const uint32_t hcp_ulp_candidate_target_intents = supramatic::ulp::tick_ordered_motion;
extern "C" const supramatic::ulp::Contract hcp_ulp_candidate_contract = HCP_ULP_CANDIDATE_CONTRACT;
#else
extern "C" const uint32_t hcp_ulp_target_intents = supramatic::ulp::tick_ordered_motion;
#endif
extern "C" {
struct RuntimeRetention {
    supramatic::ulp::CpuRetention          owner;
    supramatic::ulp::flash::Receipt        flash;
    supramatic::ulp::continuation::Receipt update;
    supramatic::ulp::migration::Receipt    migration;
    supramatic::ulp::OtaWatermarks         ota_watermarks;
};
static_assert(std::is_trivial<RuntimeRetention>::value && sizeof(RuntimeRetention) == 1004);
static_assert(offsetof(RuntimeRetention, flash) == 372 &&
              offsetof(RuntimeRetention, update) == 468 &&
              offsetof(RuntimeRetention, migration) == 744 &&
              offsetof(RuntimeRetention, ota_watermarks) == 964);
RTC_NOINIT_ATTR RuntimeRetention hcp_ulp_runtime_retained;
}
// A single allocation fixes all previous subrecord addresses independently of
// archive extraction order. Symbol sizes retain the deployed standalone ABI.
asm(".global hcp_ulp_retained\n.set hcp_ulp_retained,hcp_ulp_runtime_retained\n"
    ".type hcp_ulp_retained,@object\n.size hcp_ulp_retained,372\n"
    ".global hcp_ulp_flash_receipt\n.set hcp_ulp_flash_receipt,hcp_ulp_runtime_retained+372\n"
    ".type hcp_ulp_flash_receipt,@object\n.size hcp_ulp_flash_receipt,96\n"
    ".global hcp_ulp_update_receipt\n.set hcp_ulp_update_receipt,hcp_ulp_runtime_retained+468\n"
    ".type hcp_ulp_update_receipt,@object\n.size hcp_ulp_update_receipt,276\n"
    ".global hcp_ulp_ota_watermarks\n.set hcp_ulp_ota_watermarks,hcp_ulp_runtime_retained+964\n"
    ".type hcp_ulp_ota_watermarks,@object\n.size hcp_ulp_ota_watermarks,40\n");
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
asm(".global hcp_ulp_migration_receipt\n.set "
    "hcp_ulp_migration_receipt,hcp_ulp_runtime_retained+744\n"
    ".type hcp_ulp_migration_receipt,@object\n.size hcp_ulp_migration_receipt,220\n");
#endif
namespace supramatic {
namespace {
constexpr ulp::ResidentLayout layout = {HCP_ULP_LAYOUT};
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
constexpr ulp::ResidentLayout candidate_layout = {HCP_ULP_CANDIDATE_LAYOUT};
#endif
std::atomic<unsigned> active_index{};
ulp::Owner&           ulp_owner = hcp_ulp_retained.owner;
volatile ulp::Shared& channel() {
    return *reinterpret_cast<volatile ulp::Shared*>(0x50000000U +
                                                    ulp::active_contract().shared_offset);
}
uint32_t owner_check() {
    const auto* p = reinterpret_cast<const uint8_t*>(&ulp_owner);
    uint32_t    h = 2166136261U;
    for (size_t i = 0; i < offsetof(ulp::Owner, check); ++i) h = (h ^ p[i]) * 16777619U;
    return h;
}
bool known_owner() {
    if (ulp_owner.magic != 0x554f5731 || !ulp_owner.cookie || ulp_owner.check != owner_check())
        return false;
    if (!std::memcmp(&ulp_owner.contract, &hcp_ulp_contract, sizeof(ulp::Contract))) {
        active_index.store(0);
        return true;
    }
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    if (!std::memcmp(&ulp_owner.contract, &hcp_ulp_candidate_contract, sizeof(ulp::Contract)) &&
        ulp_migration::allows(hcp_ulp_candidate_contract, ulp_owner.cookie)) {
        active_index.store(1);
        return true;
    }
#endif
    return false;
}
bool verify_code(UlpDiagnostics& diagnostic, bool cold) {
    diagnostic.verify_stage = 1;
    diagnostic.verify_words = 0;
    const auto& c           = ulp::active_contract();
    if (!ulp::resident_layout_valid(c, ulp::resident_image(active_index.load()).layout))
        return false;
    const auto             verify_started = esp_timer_get_time();
    mbedtls_sha256_context hash;
    mbedtls_sha256_init(&hash);
    diagnostic.verify_stage = 2;
    int         error       = mbedtls_sha256_starts(&hash, 0);
    const auto* code        = reinterpret_cast<volatile const uint32_t*>(0x50000000U);
    if (!error)
        error = ulp::hash_code_words(
            c.immutable_bytes / 4, cold,
            [&](uint32_t i) {
                const uint32_t word     = code[i];
                diagnostic.verify_stage = 3;
                if (!i) diagnostic.first_word = word;
                return word;
            },
            [&](const uint32_t* words, size_t bytes) {
                return mbedtls_sha256_update(&hash, reinterpret_cast<const uint8_t*>(words), bytes);
            },
            [] { vTaskDelay(pdMS_TO_TICKS(1)); }, diagnostic.verify_words);
    uint8_t digest[32]{};
    if (!error) {
        diagnostic.verify_stage = 4;
        error                   = mbedtls_sha256_finish(&hash, digest);
    }
    mbedtls_sha256_free(&hash);
    diagnostic.code_verify_us   = static_cast<uint32_t>(esp_timer_get_time() - verify_started);
    diagnostic.verify_sdk_error = error;
    std::memcpy(diagnostic.code_sha, digest, 32);
    if (error) return false;
    diagnostic.verify_stage = 5;
    if (std::memcmp(digest, c.immutable_sha, 32)) return false;
    diagnostic.verify_stage = 6;
    return true;
}
using ulp::hp_mapped_time;
} // namespace
namespace ulp {
const ResidentImage& resident_image(unsigned index) {
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    static const ResidentImage primary{
        hcp_ulp_contract, layout, resident_binary_start,
        static_cast<size_t>(resident_binary_end - resident_binary_start)};
    static const ResidentImage candidate{hcp_ulp_candidate_contract, candidate_layout,
                                         ulp_binary_start,
                                         static_cast<size_t>(ulp_binary_end - ulp_binary_start)};
    return index == 1 ? candidate : primary;
#else
    (void)index;
    static const ResidentImage primary{hcp_ulp_contract, layout, ulp_binary_start,
                                       static_cast<size_t>(ulp_binary_end - ulp_binary_start)};
    return primary;
#endif
}
const Contract& active_contract() { return resident_image(active_index.load()).contract; }
unsigned        active_resident() { return active_index.load(); }
uint32_t        active_target_intents() {
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    if (active_resident() == 1) return hcp_ulp_candidate_target_intents;
#endif
    return hcp_ulp_target_intents;
}
bool motion_kernel_ready() { return active_target_intents() >= 2; }
void bind_resident(unsigned index, uint32_t cookie) {
    ulp_owner          = {};
    ulp_owner.magic    = 0x554f5731;
    ulp_owner.cookie   = cookie;
    ulp_owner.contract = resident_image(index).contract;
    ulp_owner.check    = owner_check();
    active_index.store(index);
}
} // namespace ulp
bool UlpHcpBus::read_report(ulp::ResidentReport& out, uint32_t* observed_sequence) const {
    const auto& image = ulp::resident_image(active_index.load());
    const auto  base  = image.contract.shared_offset + image.contract.report_offset;
    return ulp::read_resident_report(
        image.contract, image.layout,
        [base, observed_sequence](uint32_t offset) {
            const uint32_t word = *reinterpret_cast<volatile const uint32_t*>(0x50000000U + offset);
            if (observed_sequence && offset == base) *observed_sequence = word;
            return word;
        },
        out);
}
bool UlpHcpBus::read_state(ulp::State& out) const {
    const auto& source = channel().report;
    // Only the small calibration state is needed while LP publishes frequently.
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        const uint32_t sequence = source.sequence;
        if (!(sequence & 1U)) {
            __sync_synchronize();
            auto*       dst = reinterpret_cast<uint32_t*>(&out);
            const auto* src = reinterpret_cast<const volatile uint32_t*>(&source.state);
            for (unsigned i = 0; i < sizeof(out) / 4; ++i) dst[i] = src[i];
            __sync_synchronize();
            if (sequence == source.sequence) return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return false;
}
bool UlpHcpBus::start() {
    diagnostics_.ulp.enabled = true;
    auto fail                = [&](uint32_t reason) {
        diagnostics_.ulp.startup_error = reason;
        return false;
    };
    if (started_) return fail(1);
    report_freshness_.reset();
    diagnostics_.ulp.verified_at_boot = false;
    diagnostics_.ulp.startup_error    = 0;
    diagnostics_.ulp.last_status_us   = 0;
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    ulp_migration::initialize();
#endif
    const bool cold             = esp_reset_reason() == ESP_RST_POWERON && !reattaching_;
    diagnostics_.ulp.cold_start = cold;
    if (cold) {
        active_index.store(0);
#ifndef SUPRAMATIC_ULP_RESIDENT_BRIDGE
        hcp_ulp_runtime_retained.migration = {};
#endif
    }
    if (cold || !known_owner()) {
        // An unknown warm owner is never reset or overwritten.
        if (!cold) return fail(2);
        const auto& image = ulp::resident_image(0);
        if (!ulp::resident_layout_valid(image.contract, image.layout) || !image.bytes ||
            image.bytes > ulp::reserve_bytes)
            return fail(3);
        ulp_riscv_timer_stop();
        ulp_riscv_reset();
        if (ulp_riscv_load_binary(image.binary, image.bytes) != ESP_OK) return fail(4);
        hz_ = rtc_clk_freq_cal(esp_clk_slowclk_cal_get());
        if (hz_ < 100000 || hz_ > 200000) return fail(5);
        ulp::bind_resident(0, esp_random() | 1U);
        channel().cookie     = ulp_owner.cookie;
        channel().tick_hz    = hz_;
        channel().tick_ratio = ulp::tick_ratio(hz_);
        if (ulp_riscv_run() != ESP_OK) return fail(6);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    diagnostics_.ulp.peer_error = esp_ipc_call_blocking(
        0,
        [](void* destination) {
            *static_cast<uint32_t*>(destination) =
                *reinterpret_cast<volatile const uint32_t*>(0x50000000U);
        },
        &diagnostics_.ulp.peer_first_word);
    if (!verify_code(diagnostics_.ulp, cold)) return fail(7);
    diagnostics_.ulp.verified_at_boot = true;
    hz_                               = channel().tick_hz;
    cookie_                           = ulp_owner.cookie;
    ulp::State before{};
    if (!read_state(before)) return fail(8);
    diagnostics_.ulp.cookie  = before.cookie;
    diagnostics_.ulp.entries = before.entries;
    if (hz_ < 100000 || hz_ > 200000 || channel().tick_ratio != ulp::tick_ratio(hz_) ||
        before.magic != ulp::magic || before.schema != ulp::schema || before.cookie != cookie_ ||
        before.entries != 1)
        return fail(9);
    if (!channel().arm) {
        // Resume only an exact, verified owner that has never armed HCP. This
        // completes calibration without resetting/reloading the running ULP.
        if (channel().bit_cycles || before.bit_cycles || before.pin_faults || before.stack_faults)
            return fail(10);
        vTaskDelay(pdMS_TO_TICKS(100));
        ulp::State after{};
        if (!read_state(after)) return fail(11);
        const uint32_t fast_hz          = ulp::calibrated_fast_hz(before.cycles, after.cycles,
                                                                  before.rtc_ticks, after.rtc_ticks, hz_);
        diagnostics_.ulp.calibration_hz = fast_hz;
        if (!fast_hz || after.entries != 1 || after.cookie != cookie_ || after.pin_faults ||
            after.stack_faults)
            return fail(12);
        channel().bit_cycles = (fast_hz + 28800) / 57600;
        channel().gap_cycles =
            static_cast<uint32_t>(static_cast<uint64_t>(fast_hz) * 1750 / 1000000);
        __sync_synchronize();
        diagnostics_.ulp.arm_published_uptime_us = esp_timer_get_time();
        channel().arm                            = cookie_ ^ ulp::magic;
    }
    bool     observed = false;
    uint32_t start_sequence{};
    for (unsigned attempt = 0; attempt < 200 && !observed; ++attempt) {
        observed = read_report(report_, &start_sequence) &&
                   report_.state.bit_cycles == channel().bit_cycles &&
                   report_.state.bit_cycles >= 200 && report_.state.bit_cycles <= 500;
        if (!observed) vTaskDelay(pdMS_TO_TICKS(1));
    }
    if (!observed) return fail(13);
    if (channel().arm != (cookie_ ^ ulp::magic) || report_.state.cookie != cookie_ ||
        report_.state.entries != 1)
        return fail(14);
    control_.epoch = esp_random() | 1U;
    if (control_.epoch == report_.state.control_epoch) control_.epoch ^= 0x80000000U;
    control_.inhibit = 1;
    if (!cold && !(channel().control.sequence & 1U))
        control_.trace_enabled = channel().control.trace_enabled == 1;
    diagnostics_.ulp.report_sampling.reset(control_.trace_enabled == 1);
    action_sequence_          = report_.state.action_sequence;
    started_                  = true;
    const uint64_t attach_now = static_cast<uint64_t>(esp_timer_get_time());
    bool           seed_stamp_ok{};
    uint64_t       seed_elapsed{}, seed_age{};
    (void)report_freshness_.update(attach_now, true, start_sequence, report_.state, report_.garage,
                                   rtc_time_get(), hz_, cookie_, seed_stamp_ok, seed_elapsed,
                                   seed_age);
    publish_control(attach_now);
    drain_sequence_                         = control_.sequence;
    diagnostics_.ulp.attach_ready_uptime_us = attach_now;
    return true;
}
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
bool UlpHcpBus::reattach() {
    publisher_ = {};
    report_freshness_.reset();
    started_ = healthy_ = report_recent_ = inhibit_published_ = false;
    control_                                                  = {};
    report_                                                   = {};
    garage_                                                   = {};
    counters_                                                 = {};
    drain_sequence_                                           = 0;
    next_control_us_ = next_report_us_ = inhibit_published_us_ = 0;
    reattaching_                                               = true;
    const bool result                                          = start();
    reattaching_                                               = false;
    return result;
}
#endif
bool UlpHcpBus::publish_control(uint64_t now_us) {
    control_.sequence += 2U;
    const uint64_t ticks = rtc_time_get();
    if (!healthy_) publisher_.discard_staged_motion();
    const auto renewal =
        publisher_.publish(control_, ticks, static_cast<uint64_t>(esp_timer_get_time()), hz_,
                           report_.state.consumed[1]);
    next_control_us_ =
        now_us + (renewal.wait_us && renewal.wait_us < 10'000 ? renewal.wait_us : 10'000);
    auto& target    = channel().control;
    target.sequence = control_.sequence | 1U;
    __sync_synchronize();
    auto*       dst = reinterpret_cast<volatile uint32_t*>(&target);
    const auto* src = reinterpret_cast<const uint32_t*>(&control_);
    for (unsigned i = 1; i < sizeof(control_) / 4; ++i) dst[i] = src[i];
    __sync_synchronize();
    target.sequence = control_.sequence;
    if (control_.inhibit) {
        if (!inhibit_published_) {
            inhibit_published_    = true;
            inhibit_published_us_ = now_us;
        }
    } else {
        inhibit_published_ = false;
    }
    return renewal.lease_expired;
}
bool UlpHcpBus::poll(uint64_t now) {
    if (!started_) return false;
    const bool lease_expired = now >= next_control_us_ && publish_control(now);
    // Bound HP traffic on the RTC memory bus. Cached receipts keep their age.
    if (now < next_report_us_) return lease_expired;
    ulp::ResidentReport latest{};
    uint32_t            observed_sequence{};
    const bool          coherent = read_report(latest, &observed_sequence);
    // Avoid FreeRTOS 1 ms tick-boundary aliasing on busy seqlock retries.
    next_report_us_ = coherent ? ulp::next_report_poll_us(now, true) : now + 500;
    if (!coherent) latest = report_; // A busy writer cannot freshen this cached receipt.
    const bool new_status =
        coherent && (latest.state.runtime_flags & 2U) &&
        (!(report_.state.runtime_flags & 2U) || report_.state.cookie != latest.state.cookie ||
         report_.state.last_status_ticks != latest.state.last_status_ticks);
    report_           = latest;
    const auto& s     = latest.state;
    uint64_t    stamp = rtc_time_get();
    if (stamp < s.rtc_ticks) stamp = rtc_time_get();
    bool       stamp_ok      = false;
    uint64_t   elapsed_ticks = 0;
    uint64_t   report_age_us = UINT64_MAX;
    const bool recent =
        report_freshness_.update(now, coherent, observed_sequence, s, latest.garage, stamp, hz_,
                                 cookie_, stamp_ok, elapsed_ticks, report_age_us);
    auto& sampling = diagnostics_.ulp.report_sampling;
    if (sampling.enabled) sampling.sample(coherent, stamp_ok ? report_age_us : UINT64_MAX);
    report_recent_ = recent;
    healthy_       = report_recent_ && s.control_epoch == control_.epoch && !s.pin_faults &&
               !s.stack_faults && !s.rx_timing_errors && !s.tx_timing_errors;
    garage_ = latest.garage;
    if (!stamp_ok) garage_ = {}; // An impossible future sample is never fresh.
    ulp::normalize_resident_state(garage_);
    const uint64_t lp_now = s.now_us + (stamp_ok ? ulp::ticks_to_us(elapsed_ticks, hz_) : 0);
    garage_.last_bus_us   = hp_mapped_time(garage_.last_bus_us, lp_now, now, garage_.bus_seen);
    garage_.last_state_us = hp_mapped_time(garage_.last_state_us, lp_now, now, garage_.state_valid);
    garage_.last_position_us =
        hp_mapped_time(garage_.last_position_us, lp_now, now, garage_.position_valid);
    garage_.last_light_us = hp_mapped_time(garage_.last_light_us, lp_now, now, garage_.light_valid);
    garage_.last_error_us =
        hp_mapped_time(garage_.last_error_us, lp_now, now, garage_.actuator_error_valid);
    garage_.last_broadcast_us =
        hp_mapped_time(garage_.last_broadcast_us, lp_now, now, garage_.raw_feedback_valid);
    garage_.last_obstruction_us =
        hp_mapped_time(garage_.last_obstruction_us, lp_now, now, garage_.obstruction_valid);
    bool feedback            = garage_.state_valid || garage_.position_valid || garage_.light_valid;
    garage_.last_feedback_us = hp_mapped_time(garage_.last_feedback_us, lp_now, now, feedback);
    counters_                = latest.counters;
    auto& diagnostic         = diagnostics_.ulp;
    diagnostic.enabled       = true;
    diagnostic.verified_at_boot     = started_;
    diagnostic.cookie               = s.cookie;
    diagnostic.entries              = s.entries;
    diagnostic.bit_cycles           = s.bit_cycles;
    diagnostic.rx_max_late          = s.rx_max_late;
    diagnostic.tx_max_late          = s.tx_max_late;
    diagnostic.pin_faults           = s.pin_faults;
    diagnostic.stack_faults         = s.stack_faults;
    diagnostic.rx_timing_errors     = s.rx_timing_errors;
    diagnostic.tx_timing_errors     = s.tx_timing_errors;
    diagnostic.control_epoch        = s.control_epoch;
    diagnostic.control_sequence     = s.control_sequence;
    diagnostic.inhibited            = s.inhibited;
    diagnostic.max_status_gap_ticks = s.max_status_gap_ticks;
    if (!recent || !(s.runtime_flags & 2U))
        diagnostic.last_status_us = 0;
    else if (new_status) {
        const uint32_t ticks_since_reply = static_cast<uint32_t>(s.rtc_ticks) - s.last_status_ticks;
        const auto     age               = ulp::ticks_to_us(elapsed_ticks + ticks_since_reply, hz_);
        diagnostic.last_status_us        = age < now ? now - age : 0;
    }
    diagnostic.startup_frame_bytes = latest.startup_bytes & 0xffffU;
    if (diagnostic.cold_start && !diagnostic.first_reply_observed_uptime_us && s.replies)
        diagnostic.first_reply_observed_uptime_us = now;
    diagnostics_.rx_bytes         = s.rx_bytes;
    diagnostics_.rx_overflows     = s.overflows;
    diagnostics_.parity_errors    = s.parity_errors;
    diagnostics_.frame_errors     = s.framing_errors;
    diagnostics_.rx_driver_errors = s.rx_timing_errors + s.pin_faults + s.stack_faults;
    diagnostics_.tx_errors        = s.tx_timing_errors;
    diagnostics_.replies          = s.replies;
    diagnostics_.expired_intents  = s.expired_intents;
    diagnostics_.last_frame_size  = latest.frame_size;
    std::memcpy(diagnostics_.last_frame_header, latest.frame_header, sizeof(latest.frame_header));
    if (s.runtime_flags & 4U) {
        diagnostics_.last_transfer_size     = 0;
        diagnostics_.first_error_size       = latest.transfer_size;
        diagnostics_.first_error_kind       = (s.runtime_flags & 16U) ? 2 : 1;
        diagnostics_.first_error_time_valid = latest.transfer_size != 0;
        diagnostics_.first_error_us =
            hp_mapped_time(latest.transfer_us, lp_now, now, diagnostics_.first_error_time_valid);
        std::memcpy(diagnostics_.first_error, latest.transfer, sizeof(latest.transfer));
        diagnostics_.first_error_trace_count     = (s.runtime_flags & 256U) ? 1 : 0;
        diagnostics_.first_error_trace_quantum   = 1;
        diagnostics_.first_error_start_deltas[0] = latest.startup_bytes >> 16U;
        diagnostics_.first_error_idle_cycles     = s.runtime_flags >> 16U;
        const auto count                         = ulp::trace_short_count(latest.transfer_size);
        if ((s.runtime_flags & 256U) && count) {
            diagnostics_.first_error_trace_count   = count;
            diagnostics_.first_error_trace_quantum = 256;
            for (unsigned i = 0; i < count; ++i)
                diagnostics_.first_error_start_deltas[i] =
                    ulp::trace_short_read(latest.transfer, latest.transfer_size, count, i);
            diagnostics_.first_error_start_deltas[count - 1] = latest.startup_bytes >> 16U;
        }
    } else {
        diagnostics_.last_transfer_size = latest.transfer_size;
        bool transferred                = latest.transfer_size != 0;
        diagnostics_.last_transfer_us =
            hp_mapped_time(latest.transfer_us, lp_now, now, transferred);
        std::memcpy(diagnostics_.last_transfer, latest.transfer, sizeof(latest.transfer));
    }
    return lease_expired;
}
void UlpHcpBus::set_diagnostics(bool enabled) {
    if (diagnostics_.ulp.report_sampling.enabled != enabled)
        diagnostics_.ulp.report_sampling.reset(enabled);
    if (control_.trace_enabled == static_cast<uint32_t>(enabled)) return;
    control_.trace_enabled = enabled;
    next_control_us_       = 0;
}
void UlpHcpBus::set_inhibited(bool value) {
    if (control_.inhibit == static_cast<uint32_t>(value)) return;
    if (value) publisher_.discard_staged_motion();
    control_.inhibit   = value;
    drain_sequence_    = control_.sequence + 2U;
    inhibit_published_ = false;
    next_control_us_   = 0;
}
bool UlpHcpBus::drained() const {
    return started_ && healthy_ && control_.inhibit && report_.state.inhibited &&
           report_.state.control_epoch == control_.epoch &&
           static_cast<int32_t>(report_.state.control_sequence - drain_sequence_) >= 0;
}
bool UlpHcpBus::update_inhibit_confirmed(uint64_t now_us) const {
    return ulp::update_inhibit_confirmed(started_, report_recent_, healthy_, control_.inhibit != 0,
                                         inhibit_published_, inhibit_published_us_, now_us,
                                         control_.epoch, drain_sequence_, cookie_, report_.state);
}
bool UlpHcpBus::reset_inhibit_confirmed(uint64_t now_us) const {
    return ulp::reset_inhibit_confirmed(started_, report_recent_, control_.inhibit != 0,
                                        inhibit_published_, inhibit_published_us_, now_us,
                                        control_.epoch, drain_sequence_, report_.state);
}
void UlpHcpBus::cancel_commands() {
    publisher_.cancel_all(control_);
    next_control_us_ = 0;
}
void UlpHcpBus::cancel_motion() {
    publisher_.cancel_motion(control_);
    next_control_us_ = 0;
}
void UlpHcpBus::cancel_light() {
    ++control_.cancel_light;
    control_.intents[2].command = 0;
    next_control_us_            = 0;
}
uint64_t UlpHcpBus::motion_clock_ticks() { return rtc_time_get(); }
uint64_t UlpHcpBus::motion_feedback_ticks() const {
    return ulp::hp_feedback_ticks(report_.state, report_.garage, hz_);
}
bool UlpHcpBus::submit(DoorCommand command, uint64_t now, uint64_t expires,
                       uint64_t admission_ticks, uint64_t position_window_us) {
    if (!started_ || !healthy_ || control_.inhibit || command == DoorCommand::None ||
        command == DoorCommand::Position)
        return false;
    const bool     light = command == DoorCommand::LightOn || command == DoorCommand::LightOff;
    const uint64_t life  = light ? GarageCommands::light_lifetime_us : GarageCommands::lifetime_us;
    if (!expires) expires = now + life;
    if (expires <= now || expires - now > life) return false;
    const uint32_t target_intents = ulp::active_target_intents();
    if (target_intents < 2) return false;
    // Sample the RTC first, then the HP clock. Time spent since the worker polled the bus,
    // including preemption, must not extend an existing intent past its absolute deadline.
    const uint64_t ticks      = rtc_time_get();
    const uint64_t sampled_us = static_cast<uint64_t>(esp_timer_get_time());
    if (sampled_us < now || sampled_us >= expires) return false;
    if (light) {
        ulp::write_hp_intent(control_.intents[2], command,
                             ulp::hp_light_expires_ticks(ticks, expires - sampled_us, hz_));
    } else {
        const auto clock = position_window_us
                               ? ulp::HpControlPublisher::ClockSample{ticks, sampled_us}
                               : ulp::HpControlPublisher::ClockSample{};
        if (admission_ticks > ticks ||
            !publisher_.stage_motion(control_, command, admission_ticks,
                                     position_window_us ? position_window_us : life, expires, hz_,
                                     clock, target_intents))
            return false;
    }
    next_control_us_ = 0;
    return true;
}
uint16_t UlpHcpBus::take_last_action() {
    if (report_.state.action_sequence == action_sequence_) return 0;
    action_sequence_ = report_.state.action_sequence;
    return report_.state.last_action;
}
} // namespace supramatic
