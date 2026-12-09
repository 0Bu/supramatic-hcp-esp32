// SPDX-License-Identifier: MIT
#include "ota.hpp"
#include "logic/ota_retention.hpp"
#ifdef SUPRAMATIC_HCP_ULP
#include "ulp/owner.hpp"
#include "ulp_flash_probe.hpp"
#include "ulp_update_guard.hpp"
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
#include "ulp/resident_image.hpp"
#include "hcp_ulp_migration.hpp"
#endif
#endif
#include "diagnostics.hpp"
#include "board_profile.hpp"
#include "monitoring.hpp"
#include "hcp_bus_esp32.hpp"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace {
constexpr supramatic::ota::Descriptor ota_descriptor() {
    supramatic::ota::Descriptor descriptor{};
#ifdef SUPRAMATIC_OTA_STABLE_BUILD
    constexpr char channel[sizeof(descriptor.identity.channel)] = "stable";
    for (size_t i = 0; i < sizeof(channel); ++i) descriptor.identity.channel[i] = channel[i];
#endif
    return descriptor;
}
} // namespace

// The SDK linker places this immediately after esp_app_desc_t, inside the signed image.
extern "C" const supramatic::ota::Descriptor supramatic_ota_identity

#if defined(__APPLE__)
    __attribute__((used, section("__TEXT,__ota_desc")))
#else
    __attribute__((used, section(".rodata_custom_desc")))
#endif
    = ota_descriptor();
namespace supramatic::ota {
namespace {
enum class Phase : uint8_t {
    Idle,
    AwaitingPause,
    Receiving,
    Rejected,
    Rebooting,
    Probation,
    Confirmed,
    Fault
};
std::atomic<Phase>     phase{Phase::Idle};
std::atomic<bool>      pending{}, boot_ok{};
std::atomic<uint32_t>  received{}, total{};
std::atomic<uint64_t>  reboot_at{};
const esp_partition_t* staged_partition{}; // Published to the owner by reboot_at.
std::atomic<unsigned>  activity{};
std::atomic<bool>      monitor_abort{};
std::atomic<unsigned>  transfer_quiesce_depth{};
std::atomic<uint32_t>  op_min_free{UINT32_MAX}, op_min_largest{UINT32_MAX};
portMUX_TYPE           mux = portMUX_INITIALIZER_UNLOCKED;
Health                 health;
char                   message[96] = "ready", image_sha[65]{};
bool                   approved_boot{}, legacy_bench_boot{};
Probation              probation;
ProtocolWatch          protocol_watch;
bool                   require_protocol{};
esp_timer_handle_t     guard_timer{};
using BenchTicket   = retention::BenchTicket;
using AttemptReport = retention::AttemptReport;
using BusTicket     = retention::BusTicket;
#ifdef SUPRAMATIC_HCP_ULP
BenchTicket&          ticket           = hcp_ulp_retained.ticket;
AttemptReport&        retained_attempt = hcp_ulp_retained.attempt;
BusTicket&            retained_bus     = hcp_ulp_retained.bus;
ulp::RestartReceipt   previous_restart{};
std::atomic<uint64_t> ulp_restart_at{};
bool                  ulp_first_status_seen{};
constexpr uint64_t    ulp_first_status_timeout_ms = 3000;
#else
// Legacy UART images retain the deployed addresses, including rollback.
RTC_NOINIT_ATTR BusTicket     retained_bus;
RTC_NOINIT_ATTR AttemptReport retained_attempt;
RTC_NOINIT_ATTR BenchTicket   ticket;
#endif
AttemptReport previous_attempt{};
AttemptReport current_attempt{};
uint64_t      next_health_log{};
uint32_t      report_crc(const void* record, size_t bytes) {
    const auto* data  = static_cast<const uint8_t*>(record);
    uint32_t    value = 0xFFFFFFFF;
    for (size_t i = 0; i < bytes; ++i) {
        value ^= data[i];
        for (unsigned b = 0; b < 8; ++b) value = (value >> 1) ^ ((value & 1) ? 0xEDB88320U : 0U);
    }
    return ~value;
}
uint64_t now_ms() { return static_cast<uint64_t>(esp_timer_get_time()) / 1000; }
uint32_t ticket_crc() { return report_crc(&ticket, offsetof(BenchTicket, check)); }
bool     report_valid(const AttemptReport& report) {
    return report.magic == 0x534D4F44 && report.schema == 1 &&
           report.check == report_crc(&report, offsetof(AttemptReport, check));
}
void retain_attempt() {
    current_attempt.check = report_crc(&current_attempt, offsetof(AttemptReport, check));
    retained_attempt      = current_attempt;
}
void note(const char* text) {
    portENTER_CRITICAL(&mux);
    std::snprintf(message, sizeof(message), "%s", text);
    portEXIT_CRITICAL(&mux);
}
Health health_copy() {
    portENTER_CRITICAL(&mux);
    auto copy = health;
    portEXIT_CRITICAL(&mux);
    return copy;
}
const char* phase_name(Phase value) {
    switch (value) {
    case Phase::Idle:
        return "ready";
    case Phase::AwaitingPause:
#ifdef SUPRAMATIC_HCP_ULP
        return "awaiting_ulp_continuation";
#else
        return "awaiting_hcp_pause";
#endif
    case Phase::Receiving:
        return "receiving";
    case Phase::Rejected:
        return "rejected";
    case Phase::Rebooting:
        return "rebooting";
    case Phase::Probation:
        return "probation";
    case Phase::Confirmed:
        return "confirmed";
    case Phase::Fault:
        return "fault";
    }
    return "fault";
}
int respond(httpd_req_t* req, int status, const char* text) {
    char body[192]{};
    std::snprintf(body, sizeof(body), "{\"ok\":%s,\"message\":\"%s\"}",
                  status < 400 ? "true" : "false", text);
    httpd_resp_set_status(req, status == 200   ? "200 OK"
                               : status == 202 ? "202 Accepted"
                               : status == 403 ? "403 Forbidden"
                               : status == 409 ? "409 Conflict"
                               : status == 413 ? "413 Payload Too Large"
                               : status == 415 ? "415 Unsupported Media Type"
                               : status == 503 ? "503 Service Unavailable"
                                               : "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    auto result = httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    return status >= 400 ? ESP_FAIL : result;
}
void update_op_min(std::atomic<uint32_t>& target, uint32_t sample) noexcept {
    auto current = target.load(std::memory_order_relaxed);
    while (sample < current &&
           !target.compare_exchange_weak(current, sample, std::memory_order_relaxed)) {}
}
void trace_ota_memory(const char* stage) {
    constexpr unsigned caps       = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const auto         free_bytes = static_cast<uint32_t>(heap_caps_get_free_size(caps));
    const auto         largest    = static_cast<uint32_t>(heap_caps_get_largest_free_block(caps));
    update_op_min(op_min_free, free_bytes);
    update_op_min(op_min_largest, largest);
    diagnostics::print("OTA_MEM stage=%s free=%u largest=%u min_free=%u min_largest=%u\n", stage,
                       static_cast<unsigned>(free_bytes), static_cast<unsigned>(largest),
                       static_cast<unsigned>(op_min_free.load(std::memory_order_relaxed)),
                       static_cast<unsigned>(op_min_largest.load(std::memory_order_relaxed)));
}
template <typename Guard>
bool wait_for_verification_headroom(Guard&& guard, unsigned max_attempts) {
    unsigned streak = 0;
    for (unsigned attempt = 0;; ++attempt) {
        if (!guard()) return false;
        constexpr unsigned caps       = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        const auto         free_bytes = static_cast<uint32_t>(heap_caps_get_free_size(caps));
        const auto         largest = static_cast<uint32_t>(heap_caps_get_largest_free_block(caps));
        update_op_min(op_min_free, free_bytes);
        update_op_min(op_min_largest, largest);
        streak =
            headroom_streak_next(streak, validation_stable_samples, free_bytes, largest,
                                 validation_heap_reserve_bytes, validation_largest_block_bytes);
        if (streak >= validation_stable_samples) return true;
        if (attempt + 1 >= max_attempts) return false;
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}
bool same_slot(const esp_partition_t* a, const esp_partition_t* b);
void rollback(int32_t cause = ESP_OK) {
#ifdef SUPRAMATIC_HCP_ULP
    ulp_update::failed();
#endif
    portENTER_CRITICAL(&mux);
    current_attempt.stage     = 3; // rejected probation or failed native confirmation
    current_attempt.sdk_error = cause;
    retain_attempt();
    portEXIT_CRITICAL(&mux);
    note("probation failed; rolling back");
    phase.store(Phase::Fault);
    diagnostics::print("OTA probation=failed action=rollback\n");
    const auto error = same_slot(esp_ota_get_running_partition(), esp_ota_get_boot_partition())
                           ? esp_ota_mark_app_invalid_rollback_and_reboot()
                           : ESP_FAIL;
    diagnostics::print("OTA rollback_error=%d action=restart\n", error);
    esp_restart(); // still pending: the bootloader rejects it on the next boot
}
void probation_deadline(void*) {
    if (pending.load()) {
#ifdef SUPRAMATIC_HCP_ULP
        ulp_update::probation_timeout();
#endif
        portENTER_CRITICAL(&mux);
        current_attempt.stage = 4; // independent deadline, owner may have stopped
        retain_attempt();
        portEXIT_CRITICAL(&mux);
        esp_restart();
    }
}
bool same(const char* wanted, const char* got) { return std::strcmp(wanted, got) == 0; }
bool update_guard_held() {
#ifdef SUPRAMATIC_HCP_ULP
    return ulp_update::held();
#else
    return hcp_pause_valid();
#endif
}

bool same_slot(const esp_partition_t* a, const esp_partition_t* b) {
    return a && b && a->address == b->address;
}
bool native_confirmed(const esp_partition_t* slot) {
    esp_ota_img_states_t state{};
    return slot && esp_ota_get_state_partition(slot, &state) == ESP_OK &&
           (state == ESP_OTA_IMG_VALID || state == ESP_OTA_IMG_UNDEFINED);
}
bool valid_slot(const esp_partition_t* slot) {
    return slot && slot->size == slot_bytes &&
           (slot->address == 0x80000 || slot->address == 0x400000);
}
bool safe_slots(const esp_partition_t* running, const esp_partition_t* next) {
    return valid_slot(running) && valid_slot(next) && !same_slot(running, next);
}
void log_upload_health(const char* stage, uint32_t min_free, uint32_t min_largest,
                       bool allow_disconnected_ulp = false) {
    constexpr unsigned caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const auto         h    = health_copy();
    const auto         bus  = read_hcp_observation();
    const auto         now  = static_cast<uint64_t>(esp_timer_get_time());
    const auto issues = health_issues(h, bus, now, min_free, min_largest, allow_disconnected_ulp);
    const auto live_free    = static_cast<uint32_t>(heap_caps_get_free_size(caps));
    const auto live_largest = static_cast<uint32_t>(heap_caps_get_largest_free_block(caps));
    diagnostics::print("OTA_UPLOAD_HEALTH stage=%s issues=0x%04x snap_free=%u snap_largest=%u "
                       "live_free=%u live_largest=%u min_free=%u min_largest=%u\n",
                       stage, static_cast<unsigned>(issues), static_cast<unsigned>(h.free_internal),
                       static_cast<unsigned>(h.largest_internal), static_cast<unsigned>(live_free),
                       static_cast<unsigned>(live_largest), static_cast<unsigned>(min_free),
                       static_cast<unsigned>(min_largest));
}
bool wait_stream_health_refresh(uint32_t min_free, uint32_t min_largest,
                                bool allow_disconnected_ulp = false) {
    constexpr unsigned caps           = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    constexpr uint32_t heap_only_mask = HeapReserve | LargestBlockReserve;
    for (unsigned attempt = 0;; ++attempt) {
        const auto h   = health_copy();
        const auto bus = read_hcp_observation();
        const auto now = static_cast<uint64_t>(esp_timer_get_time());
        const auto issues =
            health_issues(h, bus, now, min_free, min_largest, allow_disconnected_ulp);
        if (issues == 0) return true;
        if (attempt >= 5 || (issues & ~heap_only_mask) != 0) return false;
        const auto live_free    = static_cast<uint32_t>(heap_caps_get_free_size(caps));
        const auto live_largest = static_cast<uint32_t>(heap_caps_get_largest_free_block(caps));
        if (!headroom_ok(live_free, live_largest, min_free, min_largest)) return false;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
bool busy_without_activity() {
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    if (ulp_migration::busy()) return true;
#endif
#ifdef SUPRAMATIC_HCP_ULP
    if (ulp_restart_at.load() || flash_probe::busy()) return true;
#endif
    const auto value = phase.load();
    return value == Phase::AwaitingPause || value == Phase::Receiving ||
           value == Phase::Rebooting || pending.load();
}
const char* admission_block(bool     allow_transient_management = false,
                            uint32_t min_free                   = heap_reserve_bytes,
                            uint32_t min_largest                = largest_block_reserve_bytes,
                            bool     inhibit_held               = false) {
#ifdef SUPRAMATIC_HCP_ULP
    uint8_t target[32]{};
    if (ulp_update::cancelled_target(target)) return "boot_selection_recovery_required";
#endif
    const auto* running = esp_ota_get_running_partition();
    if (!boot_ok.load() || pending.load() || !native_confirmed(running) ||
        !same_slot(running, esp_ota_get_boot_partition()))
        return "boot_not_confirmed";
    if (inhibit_held) {
        if (busy_without_activity() || activity.load() != 2) return "update_busy";
    } else if (busy() ||
               (allow_transient_management ? activity.load() >= 2 : activity.load() != 0)) {
        return "update_busy";
    }
    if (!version(esp_app_get_description()->version).valid) return "development_channel_required";
    if (!safe_slots(running, esp_ota_get_next_update_partition(running)))
        return "inactive_slot_unavailable";
    bool allow_disconnected_ulp = false;
#ifdef SUPRAMATIC_HCP_ULP
    const auto elig = ulp_update::eligibility(previous_restart);
    if (elig == ulp_update::Eligibility::Blocked) return ulp_update::blocked_reason();
    allow_disconnected_ulp = elig == ulp_update::Eligibility::Disconnected;
#endif
    const auto h   = health_copy();
    const auto bus = read_hcp_observation();
    if (!healthy(h, bus, static_cast<uint64_t>(esp_timer_get_time()), min_free, min_largest,
                 allow_disconnected_ulp))
        return "update_health";
    return nullptr;
}
#ifdef SUPRAMATIC_HCP_ULP
bool restore_selection(bool allow_write) {
    uint8_t target[32]{};
    if (!ulp_update::cancelled_target(target)) return false;
    const auto* running = esp_ota_get_running_partition();
    const auto* boot    = esp_ota_get_boot_partition();
    const auto* next    = esp_ota_get_next_update_partition(running);
    if (!safe_slots(running, next) || !native_confirmed(running) || !boot) return false;
    if (!same_slot(boot, running)) {
        esp_ota_img_states_t state{};
        esp_app_desc_t       description{};
        if (!allow_write || !same_slot(boot, next) ||
            esp_ota_get_state_partition(boot, &state) != ESP_OK || state != ESP_OTA_IMG_NEW ||
            esp_ota_get_partition_description(boot, &description) != ESP_OK ||
            std::memcmp(description.app_elf_sha256, target, sizeof(target)))
            return false;
        // The pinned SDK invalidates the active otadata entry. We just verified
        // it points at the unbooted candidate and the running app is confirmed.
        (void)esp_ota_mark_app_invalid_rollback();
        if (!same_slot(esp_ota_get_boot_partition(), running) || !native_confirmed(running))
            return false;
    }
    ulp_update::failed(); // Require a fresh same-image restart and scratch proof.
    boot_ok.store(true);
    phase.store(Phase::Rejected);
    note("Previous boot slot verified; qualify again");
    return true;
}
#endif
} // namespace
void initialize() {
#ifdef SUPRAMATIC_HCP_ULP
    if (esp_reset_reason() == ESP_RST_SW &&
        ulp::restart_valid(hcp_ulp_retained.restart, esp_app_get_description()->app_elf_sha256))
        previous_restart = hcp_ulp_retained.restart;
    hcp_ulp_retained.restart = {};
#endif
    // Read before starting the guard; this survives a software reset/rollback, not power loss.
    if (report_valid(retained_attempt)) previous_attempt = retained_attempt;
    const auto*          running = esp_ota_get_running_partition();
    esp_ota_img_states_t state{};
    const auto           error = running ? esp_ota_get_state_partition(running, &state) : ESP_FAIL;
    pending.store(error == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY);
    boot_ok.store(native_confirmed(running) && same_slot(running, esp_ota_get_boot_partition()));
#ifdef SUPRAMATIC_HCP_ULP
    ulp_update::initialize(pending.load());
    flash_probe::initialize(ulp_update::inherited_root());
    if (boot_ok.load() && state == ESP_OTA_IMG_VALID && ulp_update::recover_confirmed_boot())
        phase.store(Phase::Confirmed);
    uint8_t cancelled[32]{};
    if (!pending.load() && ulp_update::cancelled_target(cancelled) && !restore_selection(false)) {
        phase.store(Phase::Fault);
        note("Boot selection recovery required");
        return;
    }
#endif
    const auto running_version = version(esp_app_get_description()->version);
    legacy_bench_boot          = ticket.magic == 0x534D4F54;
    approved_boot =
        pending.load() && (legacy_bench_boot || ticket.magic == 0x534D4456) &&
        running_version.valid &&
        (!legacy_bench_boot || running_version.channel == ReleaseChannel::Development) &&
        ticket.check == ticket_crc() &&
        std::memcmp(ticket.elf, esp_app_get_description()->app_elf_sha256, 32) == 0;
#ifdef SUPRAMATIC_HCP_ULP
    ulp_first_status_seen = false;
    approved_boot         = approved_boot && !legacy_bench_boot && ulp_update::boot_authorized();
    if (pending.load()) {
        if (!acquire_update_inhibit()) {
            approved_boot = false;
        } else {
            const auto continuity = ulp_update::probation_continuity();
            if (continuity == ulp_update::ProbationContinuity::Held) {
                ulp_first_status_seen = true;
            } else if (continuity != ulp_update::ProbationContinuity::AwaitingFirstStatus) {
                approved_boot = false;
            }
        }
    }
#endif
    require_protocol = approved_boot && !legacy_bench_boot;
    if (approved_boot && retained_bus.magic == 0x534D4255 &&
        retained_bus.check == report_crc(&retained_bus, offsetof(BusTicket, check)) &&
        std::memcmp(retained_bus.elf, esp_app_get_description()->app_elf_sha256, 32) == 0)
        require_protocol = retained_bus.require_protocol != 0;
#ifdef SUPRAMATIC_HCP_ULP
    require_protocol = approved_boot && !ulp_update::disconnected_boot();
#endif
    retained_bus.magic = 0;
    ticket.magic       = 0;
    if (!pending.load()) {
        if (!boot_ok.load()) {
            inhibit_door_commands();
            phase.store(Phase::Fault);
            note("Boot metadata unavailable; USB recovery required");
        }
        return;
    }
    current_attempt.magic           = 0x534D4F44;
    current_attempt.schema          = 1;
    current_attempt.stage           = 1;
    current_attempt.minimum_free    = UINT32_MAX;
    current_attempt.minimum_largest = UINT32_MAX;
    std::memcpy(current_attempt.elf, esp_app_get_description()->app_elf_sha256, 32);
    retain_attempt();
    probation.started_ms = now_ms();
    phase.store(Phase::Probation);
    note(approved_boot ? "signed image probation" : "no approved probation mode");
    esp_timer_create_args_t args{};
    args.callback = probation_deadline;
    args.name     = "ota_guard";
    if (esp_timer_create(&args, &guard_timer) != ESP_OK ||
        esp_timer_start_once(guard_timer, 70'000'000) != ESP_OK)
        rollback();
    diagnostics::print("OTA probation=pending mode=%s\n",
                       approved_boot ? "development" : "unapproved");
}
void publish_health(const Health& current) {
    portENTER_CRITICAL(&mux);
    health = current;
    portEXIT_CRITICAL(&mux);
}
bool busy() { return busy_without_activity() || activity.load() >= 2; }
void begin_transfer_quiesce() noexcept {
    transfer_quiesce_depth.fetch_add(1, std::memory_order_acq_rel);
}
void end_transfer_quiesce() noexcept {
    auto current = transfer_quiesce_depth.load(std::memory_order_acquire);
    while (current > 0 && !transfer_quiesce_depth.compare_exchange_weak(
                              current, current - 1, std::memory_order_acq_rel)) {}
}
bool transfer_active() noexcept {
#ifdef SUPRAMATIC_HCP_ULP
    if (flash_probe::busy()) return true;
#endif
    return transfer_quiesce_depth.load(std::memory_order_acquire) > 0;
}
void request_monitor_abort() { monitor_abort.store(true); }
bool fault_recovery_ready(const GarageObservation& observation) {
#ifdef SUPRAMATIC_HCP_ULP
    if (activity.load() != 3 || !boot_ok.load() || pending.load() || reboot_at.load() ||
        phase.load() == Phase::Fault || ulp_restart_at.load() || flash_probe::busy() ||
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
        ulp_migration::busy() ||
#endif
        !ulp_update::recovery_ready(observation))
        return false;
    const auto* running = esp_ota_get_running_partition();
    return native_confirmed(running) && same_slot(running, esp_ota_get_boot_partition());
#else
    (void)observation;
    return false; // UART cannot survive an unacknowledged reset of the sole responder.
#endif
}
bool try_fault_recovery(const GarageObservation& observation) {
    unsigned idle = 0;
    if (!activity.compare_exchange_strong(idle, 3)) return false;
    if (fault_recovery_ready(observation)) return true;
    activity.store(0);
    return false;
}
bool try_management() {
    unsigned idle = 0;
    return !pending.load() && !reboot_at.load() && activity.compare_exchange_strong(idle, 1);
}
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
void retire_kernel_restart_proof() {
    previous_restart         = {};
    hcp_ulp_retained.restart = {};
}
#endif
void end_management() { activity.store(0); }
bool recovery_inhibits_motion() {
#ifdef SUPRAMATIC_HCP_ULP
    if (flash_probe::faulted()) return true;
#endif
    return phase.load() == Phase::Fault;
}
#ifdef SUPRAMATIC_HCP_ULP
[[gnu::noinline]] static void poll_ulp_restart() {
    const auto  o     = read_hcp_observation();
    const auto& r     = hcp_ulp_retained.restart;
    const auto  count = o.counters.crc_errors;
    if (ulp::restart_valid(r, esp_app_get_description()->app_elf_sha256) &&
        ulp::watermark_matches(hcp_ulp_ota_watermarks.restart, r.cookie, r.nonce, count) &&
        ulp::restart_ready(o, static_cast<uint64_t>(esp_timer_get_time()), count) &&
        o.transport.ulp.inhibited && o.transport.ulp.cookie == r.cookie)
        esp_restart();
    // A lost receipt cancels this single request; there is no automatic retry.
    ulp_restart_at.store(0);
    hcp_ulp_retained.restart = {};
    release_update_inhibit();
    end_management();
    note("ULP restart cancelled: continuity receipt lost");
}
#endif
[[gnu::noinline]] static bool poll_probation() {
    const auto current_health = health_copy();
    const auto bus            = read_hcp_observation();
    const auto now_us         = static_cast<uint64_t>(esp_timer_get_time());
    const auto now            = now_us / 1000;
#ifdef SUPRAMATIC_HCP_ULP
    const bool allow_disconnected_ulp = approved_boot && ulp_update::disconnected_boot();
#else
    const bool allow_disconnected_ulp = false;
#endif
    uint32_t issues = health_issues(current_health, bus, now_us, heap_reserve_bytes,
                                    largest_block_reserve_bytes, allow_disconnected_ulp);
    if (!monitoring::probation_ready()) issues |= SupervisionReserve;
    if (!approved_boot) issues |= TicketInvalid;
#ifdef SUPRAMATIC_HCP_ULP
    const auto continuity = ulp_update::probation_continuity(bus, now_us);
    if (continuity == ulp_update::ProbationContinuity::Held) {
        ulp_first_status_seen = true;
    } else if (!ulp_first_status_seen && approved_boot && now >= probation.started_ms &&
               now - probation.started_ms < ulp_first_status_timeout_ms &&
               continuity == ulp_update::ProbationContinuity::AwaitingFirstStatus) {
        issues |= HcpProtocol;
    } else {
        issues |= UlpContinuity;
        ulp_update::failed();
    }
#endif
    if (require_protocol && !protocol_watch.observe(bus, now_us)) issues |= HcpProtocol;
    if (legacy_bench_boot && !bench_quiet(bus)) issues |= BusContact;
    const auto     decision = probation.step(now, (issues & ~LargestBlockReserve) == 0,
                                             (issues & LargestBlockReserve) == 0);
    const uint32_t streak =
        probation.tracking ? static_cast<uint32_t>(now - probation.healthy_since) : 0;
    portENTER_CRITICAL(&mux);
    if (issues && !current_attempt.issues) ++current_attempt.interruptions;
    current_attempt.issues = issues;
    if (issues) current_attempt.last_issues = issues;
    current_attempt.uptime_ms          = static_cast<uint32_t>(now);
    current_attempt.healthy_ms         = streak;
    current_attempt.longest_healthy_ms = std::max(current_attempt.longest_healthy_ms, streak);
    current_attempt.free_internal      = current_health.free_internal;
    current_attempt.largest_internal   = current_health.largest_internal;
    current_attempt.minimum_free =
        std::min(current_attempt.minimum_free, current_health.free_internal);
    current_attempt.minimum_largest =
        std::min(current_attempt.minimum_largest, current_health.largest_internal);
    current_attempt.owner_stack = current_health.owner_stack;
    current_attempt.hcp_stack   = bus.stack_free_bytes;
    retain_attempt();
    portEXIT_CRITICAL(&mux);
    if (now >= next_health_log) {
        next_health_log = now + 1000;
        diagnostics::print("OTA_HEALTH uptime_ms=%u issues=0x%04x last=0x%04x healthy_ms=%u "
                           "free=%u largest=%u owner_stack=%u hcp_stack=%u\n",
                           static_cast<unsigned>(now), static_cast<unsigned>(issues),
                           static_cast<unsigned>(current_attempt.last_issues),
                           static_cast<unsigned>(streak),
                           static_cast<unsigned>(current_health.free_internal),
                           static_cast<unsigned>(current_health.largest_internal),
                           static_cast<unsigned>(current_health.owner_stack),
                           static_cast<unsigned>(bus.stack_free_bytes));
    }
    if (decision == Probation::Decision::Rollback) {
        rollback();
        return false;
    }
    if (decision == Probation::Decision::Confirm) {
#ifdef SUPRAMATIC_HCP_ULP
        if (!ulp_update::prepare_confirmation()) {
            rollback();
            return false;
        }
#endif
        const auto*          running      = esp_ota_get_running_partition();
        const auto           confirmation = same_slot(running, esp_ota_get_boot_partition())
                                                ? esp_ota_mark_app_valid_cancel_rollback()
                                                : ESP_FAIL;
        esp_ota_img_states_t state{};
        if (confirmation != ESP_OK || esp_ota_get_state_partition(running, &state) != ESP_OK ||
            state != ESP_OTA_IMG_VALID) {
            rollback(confirmation);
            return false;
        }
#ifdef SUPRAMATIC_HCP_ULP
        if (!ulp_update::held() || !ulp_update::confirmed()) {
            rollback();
            return false;
        }
#endif
        pending.store(false);
        if (guard_timer) {
            esp_timer_stop(guard_timer);
            esp_timer_delete(guard_timer);
            guard_timer = nullptr;
        }
        portENTER_CRITICAL(&mux);
        current_attempt.stage = 2;
        retain_attempt();
        portEXIT_CRITICAL(&mux);
#ifdef SUPRAMATIC_HCP_ULP
        release_update_inhibit();
#endif
        boot_ok.store(true);
        phase.store(Phase::Confirmed);
        note("signed image confirmed");
        diagnostics::print("OTA probation=confirmed mode=development\n");
    }
    return true;
}
void poll() {
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    ulp_migration::poll_management();
#endif
#ifdef SUPRAMATIC_HCP_ULP
    ulp_update::observe_crc();
    if (flash_probe::poll()) {
        release_update_inhibit();
        end_management();
    }
    const auto restart_at = ulp_restart_at.load();
    if (restart_at && now_ms() >= restart_at) poll_ulp_restart();
#endif
    if (pending.load() && !poll_probation()) return;
    const auto at = reboot_at.load();
    if (at && now_ms() >= at) {
        reboot_at.store(0);
        const TransferQuiesceGuard quiesce;
        bool                       guard_ok = update_guard_held();
        bool                       headroom = false;
        if (guard_ok) {
            // esp_ota_set_boot_partition() re-runs ESP-IDF image and RSA-3072 verification.
            // Re-enter OTA quiesce, require two consecutive headroom samples before selecting the
            // boot slot, and keep Service::Owner fresh across the wait so Owner never nears its
            // 5 s supervision limit during flash/RSA verification.
            trace_ota_memory("before_boot_select");
            headroom = wait_for_verification_headroom(
                [&] {
                    monitoring::beat(monitoring::Service::Owner, false);
                    guard_ok = update_guard_held();
                    return guard_ok;
                },
                20);
        }
        bool commit = guard_ok && headroom;
#ifdef SUPRAMATIC_HCP_ULP
        if (commit) commit = ulp_update::selected();
#endif
        if (commit) monitoring::beat(monitoring::Service::Owner, false);
        if (commit && esp_ota_set_boot_partition(staged_partition) == ESP_OK &&
            same_slot(staged_partition, esp_ota_get_boot_partition()) && update_guard_held())
            esp_restart();
        staged_partition = nullptr;
#ifdef SUPRAMATIC_HCP_ULP
        if (commit)
            (void)ulp_update::cancel_selection();
        else
            ulp_update::failed();
#endif
        ticket.magic       = 0;
        retained_bus.magic = 0;
        if (commit) {
#ifdef SUPRAMATIC_HCP_ULP
            if (!restore_selection(false)) {
                boot_ok.store(false);
                phase.store(Phase::Fault);
                note("Boot selection recovery required");
            }
            release_update_inhibit();
            end_management();
#else
            // Keep the previous slot VALID. An unexpected boot of the candidate
            // has no ticket and must take the ordinary rollback path.
            inhibit_door_commands();
            boot_ok.store(false);
            phase.store(Phase::Fault);
            note("Boot commit uncertain; recovery required");
#endif
            return;
        }
        phase.store(Phase::Rejected);
        note(!guard_ok   ? "HCP pause lost; restart cancelled"
             : !headroom ? "Insufficient internal heap for boot selection"
                         : "HCP pause lost; restart cancelled");
        release_update_inhibit();
        activity.store(0);
    }
}
int build_status_json(char* body, size_t cap) {
    char detail[96]{}, sha[65]{};
    portENTER_CRITICAL(&mux);
    std::memcpy(detail, message, sizeof(detail));
    std::memcpy(sha, image_sha, sizeof(sha));
    portEXIT_CRITICAL(&mux);
    AttemptReport report{}, previous{};
    portENTER_CRITICAL(&mux);
    report   = current_attempt;
    previous = previous_attempt;
    portEXIT_CRITICAL(&mux);
    const auto* app     = esp_app_get_description();
    const auto* running = esp_ota_get_running_partition();
    const auto* boot    = esp_ota_get_boot_partition();
    const char* blocked = admission_block();
    const auto  pause   = read_hcp_observation().transport.pause;
    const char* channel =
        version(app->version).channel == ReleaseChannel::Stable ? "stable" : "dev";
    char           running_elf[65]{};
    constexpr char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; ++i) {
        running_elf[2 * i]     = hex[app->app_elf_sha256[i] >> 4];
        running_elf[2 * i + 1] = hex[app->app_elf_sha256[i] & 15];
    }
#ifdef SUPRAMATIC_HCP_ULP
    char      continuation[320]{};
    const int n = ulp_update::status_json(continuation, sizeof(continuation));
    if (n < 0 || static_cast<size_t>(n) >= sizeof(continuation)) return -1;
#endif
    return std::snprintf(
        body, cap,
        "{\"phase\":\"%s\",\"busy\":%s,\"pending_verify\":%s,\"received\":%u,\"total\":%u,"
        "\"version\":\"%.31s\",\"board\":\"%s\",\"elf_sha256\":\"%s\","
        "\"slot\":\"%s\",\"boot_slot\":\"%s\",\"boot_confirmed\":%s,\"channel\":\"%s\",\"bench_"
        "only\":"
        "false,"
        "\"development_ota\":%s,\"update_blocked\":\"%s\","
#ifdef SUPRAMATIC_HCP_ULP
        "\"development_trial\":true,\"hcp_guard\":%s,"
#endif
        "\"sha256\":\"%"
        "s\",\"message\":\"%s\","
        "\"hcp_pause\":{\"required\":%s,\"active\":%s,\"announced\":%s,\"confirmed\":%s,"
        "\"valid\":%s,\"timed_out\":%s,\"transport_fault\":%s,\"named_address\":%u,"
        "\"announcements\":%u,\"acknowledgements\":%u,\"rejected_acknowledgements\":%u},"
        "\"probation\":{\"issues\":%u,\"last_issues\":%u,\"interruptions\":%u,\"healthy_ms\":%u,"
        "\"longest_healthy_ms\":%u,\"minimum_free\":%u,\"minimum_largest\":%u,\"sdk_error\":%d},"
        "\"previous_attempt\":{\"valid\":%s,\"stage\":%u,\"uptime_ms\":%u,\"issues\":%u,"
        "\"last_issues\":%u,\"longest_healthy_ms\":%u,\"sdk_error\":%d}}",
        phase_name(phase.load()), busy() ? "true" : "false", pending.load() ? "true" : "false",
        static_cast<unsigned>(received.load()), static_cast<unsigned>(total.load()), app->version,
        board::name, running_elf, running ? running->label : "unknown",
        boot ? boot->label : "unknown",
        boot_ok.load() && !pending.load() && same_slot(running, boot) ? "true" : "false", channel,
        blocked ? "false" : "true", blocked ? blocked : "",
#ifdef SUPRAMATIC_HCP_ULP
        continuation,
#endif
        sha, detail,
#ifdef SUPRAMATIC_HCP_ULP
        "false",
#else
        "true",
#endif
        pause.active ? "true" : "false", pause.announced ? "true" : "false",
        pause.confirmed ? "true" : "false", hcp_pause_valid() ? "true" : "false",
        pause.timed_out ? "true" : "false", pause.transport_fault ? "true" : "false",
        static_cast<unsigned>(pause.named_address), static_cast<unsigned>(pause.announcements),
        static_cast<unsigned>(pause.acknowledgements),
        static_cast<unsigned>(pause.rejected_acknowledgements),
        static_cast<unsigned>(report.issues), static_cast<unsigned>(report.last_issues),
        static_cast<unsigned>(report.interruptions), static_cast<unsigned>(report.healthy_ms),
        static_cast<unsigned>(report.longest_healthy_ms),
        static_cast<unsigned>(report.minimum_free), static_cast<unsigned>(report.minimum_largest),
        static_cast<int>(report.sdk_error), report_valid(previous) ? "true" : "false",
        static_cast<unsigned>(previous.stage), static_cast<unsigned>(previous.uptime_ms),
        static_cast<unsigned>(previous.issues), static_cast<unsigned>(previous.last_issues),
        static_cast<unsigned>(previous.longest_healthy_ms), static_cast<int>(previous.sdk_error));
}

int send_status(httpd_req_t* req) {
    char      body[2048]{};
    const int count = build_status_json(body, sizeof(body));
    if (count < 0 || static_cast<size_t>(count) >= sizeof(body))
        return respond(req, 503, "OTA status exceeds buffer");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}
namespace {
bool acquire_management_for_probe(unsigned target_activity = 1) {
    for (unsigned attempt = 0;; ++attempt) {
        if (pending.load() || reboot_at.load() || busy()) return false;
        unsigned idle = 0;
        if (activity.compare_exchange_strong(idle, target_activity)) return true;
        if (idle != 1 || attempt >= 25) return false;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
struct ProbeManagementGuard {
    bool locked;
    explicit ProbeManagementGuard(unsigned target = 1)
        : locked(acquire_management_for_probe(target)) {}
    ~ProbeManagementGuard() {
        if (locked) end_management();
    }
    explicit operator bool() const { return locked; }
    ProbeManagementGuard(const ProbeManagementGuard&)            = delete;
    ProbeManagementGuard& operator=(const ProbeManagementGuard&) = delete;
};
} // namespace
#ifdef SUPRAMATIC_HCP_ULP
int recover_boot_selection(httpd_req_t* req, const char* session, Authorized authorized) {
    if (!authorized(session)) return respond(req, 403, "Invalid update session");
    char confirmation[16]{}, mode[16]{};
    if (req->content_len ||
        httpd_req_get_hdr_value_str(req, "X-Confirm-OTA-Recovery", confirmation,
                                    sizeof(confirmation)) != ESP_OK ||
        !same("RESTORE", confirmation) ||
        httpd_req_get_hdr_value_str(req, "X-OTA-Mode", mode, sizeof(mode)) != ESP_OK ||
        !same("development", mode))
        return respond(req, 400, "Explicit empty development recovery request required");
    uint8_t target[32]{};
    if (phase.load() != Phase::Fault || !ulp_update::cancelled_target(target))
        return respond(req, 409, "No cancelled boot selection to reconcile");
    const ProbeManagementGuard guard;
    if (!guard) return respond(req, 409, "update_busy");
    const auto before = read_hcp_observation();
    const auto crc    = before.counters.crc_errors;
    const auto now    = static_cast<uint64_t>(esp_timer_get_time());
    const bool live_ready =
        ulp_update::crc_ready(before, now) && ulp::restart_ready(before, now, crc);
    const bool disconnected =
        !live_ready && !flash_probe::faulted() && ulp_update::disconnected_ready(before, now);
    if (!live_ready && !disconnected) return respond(req, 409, "Fresh stationary drive required");
    const bool acquired = acquire_update_inhibit();
    const auto after    = read_hcp_observation();
    const auto after_us = static_cast<uint64_t>(esp_timer_get_time());
    const bool guard_ok =
        live_ready ? (after.transport.ulp.inhibited &&
                      after.transport.ulp.cookie == before.transport.ulp.cookie &&
                      ulp::restart_ready(after, after_us, crc))
                   : (after.transport.ulp.cookie == before.transport.ulp.cookie &&
                      ulp_update::disconnected_ready(after, after_us) &&
                      after.counters.accepted_requests == before.counters.accepted_requests &&
                      after.counters.status_polls == before.counters.status_polls &&
                      after.counters.scan_polls == before.counters.scan_polls &&
                      after.transport.replies == before.transport.replies);
    const bool restored = acquired && authorized(session) && guard_ok && restore_selection(true);
    release_update_inhibit();
    return respond(req, restored ? 200 : 409,
                   restored ? "Previous boot slot verified; qualify again"
                            : "Boot selection cannot be reconciled safely");
}
int probe_ulp_restart(httpd_req_t* req, const char* session, Authorized authorized) {
    if (!authorized(session)) return respond(req, 403, "Invalid update session");
    char confirmation[16]{}, mode[24]{}, nonce_text[9]{};
    if (req->content_len ||
        httpd_req_get_hdr_value_str(req, "X-Confirm-ULP-Restart", confirmation,
                                    sizeof(confirmation)) != ESP_OK ||
        !same("RESTART", confirmation) ||
        httpd_req_get_hdr_value_str(req, "X-ULP-Mode", mode, sizeof(mode)) != ESP_OK ||
        !same("development", mode) || httpd_req_get_hdr_value_len(req, "X-ULP-Nonce") != 8 ||
        httpd_req_get_hdr_value_str(req, "X-ULP-Nonce", nonce_text, sizeof(nonce_text)) != ESP_OK)
        return respond(req, 400, "Explicit development restart and eight-digit hex nonce required");
    uint32_t nonce = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const char c = nonce_text[i];
        const int  n = c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1);
        if (n < 0) return respond(req, 400, "Invalid restart nonce");
        nonce = (nonce << 4U) | static_cast<uint32_t>(n);
    }
    if (!nonce || !version(esp_app_get_description()->version).valid)
        return respond(req, 400, "Nonzero nonce and valid firmware version required");
    if (!boot_ok.load() || busy() || !acquire_management_for_probe())
        return respond(req, 409, "Update or management busy");
    const auto before   = read_hcp_observation();
    const auto count    = before.counters.crc_errors;
    const auto now      = static_cast<uint64_t>(esp_timer_get_time());
    bool       admitted = authorized(session) && ulp_update::crc_ready(before, now) &&
                    ulp::restart_ready(before, now, count);
    if (admitted) admitted = acquire_update_inhibit();
    const auto o = read_hcp_observation();
    if (!admitted || !authorized(session) ||
        !ulp::restart_ready(o, static_cast<uint64_t>(esp_timer_get_time()), count) ||
        o.transport.ulp.cookie != before.transport.ulp.cookie || !o.transport.ulp.inhibited) {
        release_update_inhibit();
        end_management();
        return respond(req, 409, "Fresh stationary drive and confirmed ULP inhibit required");
    }
    ulp::RestartReceipt receipt{};
    receipt.magic  = 0x55525031;
    receipt.nonce  = nonce;
    receipt.cookie = o.transport.ulp.cookie;
    std::memcpy(receipt.elf, esp_app_get_description()->app_elf_sha256, sizeof(receipt.elf));
    receipt.check                  = ulp::restart_check(receipt);
    hcp_ulp_retained.restart       = receipt;
    hcp_ulp_ota_watermarks.restart = ulp::watermark(receipt.cookie, receipt.nonce, count);
    ulp_restart_at.store(now_ms() + 1000);
    return respond(req, 202, "Same-image ULP restart scheduled; no firmware written");
}
int send_ulp_restart_status(httpd_req_t* req, [[maybe_unused]] const char* restarted_session) {
    const auto o     = read_hcp_observation();
    const auto count = o.counters.crc_errors;
    const bool observed =
        ulp::restart_valid(previous_restart, esp_app_get_description()->app_elf_sha256) &&
        previous_restart.cookie == o.transport.ulp.cookie &&
        ulp::watermark_matches(hcp_ulp_ota_watermarks.restart, previous_restart.cookie,
                               previous_restart.nonce, count) &&
        ulp::restart_ready(o, static_cast<uint64_t>(esp_timer_get_time()), count);
    char body[256]{};
    std::snprintf(body, sizeof(body),
                  "{\"nonce\":%u,\"cookie\":%u,\"software_reset_observed\":%s,"
                  "\"scheduled\":%s,\"flash_started\":false,\"ota_enabled\":false"
#ifdef SUPRAMATIC_STABLE_OTA
                  ",\"restarted_session\":\"%.32s\""
#endif
                  "}",
                  static_cast<unsigned>(previous_restart.nonce),
                  static_cast<unsigned>(previous_restart.cookie), observed ? "true" : "false",
                  ulp_restart_at.load() ? "true" : "false"
#ifdef SUPRAMATIC_STABLE_OTA
                  ,
                  observed && restarted_session ? restarted_session : ""
#endif
    );
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}
int probe_ulp_flash(httpd_req_t* req, const char* session, Authorized authorized) {
    if (!authorized(session)) return respond(req, 403, "Invalid update session");
    char confirmation[16]{}, mode[24]{}, text[9]{};
    if (req->content_len ||
        httpd_req_get_hdr_value_str(req, "X-Confirm-ULP-Flash", confirmation,
                                    sizeof(confirmation)) != ESP_OK ||
        (!same("FLASH", confirmation) && !same("RECOVER", confirmation)) ||
        httpd_req_get_hdr_value_str(req, "X-ULP-Mode", mode, sizeof(mode)) != ESP_OK ||
        !same("development", mode) || httpd_req_get_hdr_value_len(req, "X-ULP-Nonce") != 8 ||
        httpd_req_get_hdr_value_str(req, "X-ULP-Nonce", text, sizeof(text)) != ESP_OK)
        return respond(req, 400, "Explicit development flash probe and nonce required");
    uint32_t nonce = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const char c = text[i];
        const int  n = c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1);
        if (n < 0) return respond(req, 400, "Invalid probe nonce");
        nonce = (nonce << 4U) | static_cast<uint32_t>(n);
    }
    if (!nonce || !version(esp_app_get_description()->version).valid)
        return respond(req, 400, "Nonzero nonce and valid firmware version required");
    if (!boot_ok.load() || busy() ||
        !ulp::restart_valid(previous_restart, esp_app_get_description()->app_elf_sha256))
        return respond(req, 409, "Confirmed same-image restart required");
    if (!acquire_management_for_probe()) return respond(req, 409, "Update or management busy");
    const bool recover  = same("RECOVER", confirmation);
    bool       admitted = acquire_update_inhibit();
    const auto o        = read_hcp_observation();
    const auto count    = o.counters.crc_errors;
    if (!admitted || !authorized(session) || !o.transport.ulp.inhibited ||
        o.transport.ulp.cookie != previous_restart.cookie ||
        !ulp::watermark_matches(hcp_ulp_ota_watermarks.restart, previous_restart.cookie,
                                previous_restart.nonce, count) ||
        !ulp::restart_ready(o, esp_timer_get_time(), count) ||
        (!recover && !ulp_update::prepare_live_flash_probe(o)) ||
        !flash_probe::queue(nonce, count, recover)) {
        release_update_inhibit();
        end_management();
        return respond(req, 409, "Fresh stationary drive and confirmed ULP inhibit required");
    }
    return respond(req, 202, "Bounded tail flash probe queued; OTA remains locked");
}
int send_ulp_flash_status(httpd_req_t* req) {
    char      body[512]{};
    const int n = flash_probe::status_json(body, sizeof(body));
    if (n < 0 || static_cast<size_t>(n) >= sizeof(body))
        return respond(req, 500, "Probe status overflow");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, n);
}
#endif
int probe_hcp_pause(httpd_req_t* req, const char* session, Authorized authorized) {
    if (!authorized(session)) return respond(req, 403, "Invalid update session");
    if (!boot_ok.load() || busy()) return respond(req, 409, "Image not confirmed or update busy");
    char confirmation[16]{}, mode[24]{};
    if (req->content_len != 0 ||
        httpd_req_get_hdr_value_str(req, "X-Confirm-HCP-Pause", confirmation,
                                    sizeof(confirmation)) != ESP_OK ||
        !same("PROBE", confirmation) ||
        httpd_req_get_hdr_value_str(req, "X-OTA-Mode", mode, sizeof(mode)) != ESP_OK ||
        !same("development", mode) || !version(esp_app_get_description()->version).valid)
        return respond(req, 400,
                       "Empty development pause probe with explicit confirmation required");
    if (!acquire_management_for_probe(2)) return respond(req, 409, "Management or update busy");
    hcp::PauseReport report{};
    const bool       inhibited = acquire_update_inhibit();
    const bool       confirmed =
        inhibited && acquire_hcp_pause(&report) && authorized(session) && hcp_pause_valid();
    release_update_inhibit();
    activity.store(0);
    diagnostics::print(
        "HCP_PAUSE probe=%s announced=%u ack=%u named=%u timeout=%u fault=%u\n",
        confirmed ? "confirmed" : "rejected", static_cast<unsigned>(report.announcements),
        static_cast<unsigned>(report.acknowledgements), static_cast<unsigned>(report.named_address),
        report.timed_out ? 1U : 0U, report.transport_fault ? 1U : 0U);
    char body[256]{};
    std::snprintf(
        body, sizeof(body),
        "{\"confirmed\":%s,\"announced\":%s,\"named_address\":%u,\"acknowledgements\":%u,"
        "\"timed_out\":%s,\"transport_fault\":%s,\"flash_started\":false,\"reboot\":false}",
        confirmed ? "true" : "false", report.announced ? "true" : "false",
        static_cast<unsigned>(report.named_address), static_cast<unsigned>(report.acknowledgements),
        report.timed_out ? "true" : "false", report.transport_fault ? "true" : "false");
    httpd_resp_set_status(req, confirmed ? "200 OK" : "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}
namespace {
struct TransferResult {
    int         status;
    const char* message;
};

struct InputOwner {
    StableInput& input;
    ~InputOwner() { close(); }
    void close() {
        if (const auto release = input.close) {
            input.close = nullptr;
            release(input.context);
        }
    }
};

#if defined(SUPRAMATIC_ULP_RESIDENT_BRIDGE) ||                                                     \
    (defined(SUPRAMATIC_STABLE_OTA) && defined(SUPRAMATIC_HCP_ULP))
const uint8_t* active_ulp_contract() {
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    return reinterpret_cast<const uint8_t*>(&ulp::active_contract());
#else
    return supramatic_ota_identity.ulp_contract;
#endif
}
#endif

struct TransferState {
    StableInput&           input;
    size_t                 length{};
    UploadMode             mode{UploadMode::Development};
    bool                   legacy{};
    uint32_t               continuation_nonce{};
    const char*            session{};
    Authorized             authorized{};
    const StableImage*     offer{};
    std::string_view       offered_version{};
    const esp_partition_t* next{};
    const RollbackTarget*  rollback_target{};
    esp_ota_handle_t       handle{};
    bool                   started{};
    bool                   guard_started{};
    bool                   transport_failed{};
    TransferBudget         budget{};
    const char*            receive_error{"Upload interrupted or admission lost"};
    const char*            reject_reason{"Upload interrupted or admission lost"};
    int                    reject_status{400};

    bool fail(const char* why, int status = 400) {
        reject_reason = why;
        reject_status = status;
        return false;
    }

    bool allowed() {
        if (monitor_abort.load()) {
            receive_error = "Supervisor requested upload abort";
            return false;
        }
        if (const auto* why = budget.failure(now_ms())) {
#ifdef SUPRAMATIC_HCP_ULP
            transport_failed = true;
#endif
            receive_error = why;
            return false;
        }
        if (guard_started && !update_guard_held()) {
#ifdef SUPRAMATIC_HCP_ULP
            receive_error = "ULP continuation proof lost";
#else
            receive_error = "HCP pause confirmation lost";
#endif
            return false;
        }
        return authorized(session) && (!legacy || bench_quiet(read_hcp_observation()));
    }

    bool read(uint8_t* out, size_t bytes) {
        size_t got = 0;
        while (got < bytes) {
            if (!allowed()) return false;
            const int n = input.read(input.context, out + got, bytes - got);
            if (n == StableInput::timeout) continue;
            if (n <= 0 || static_cast<size_t>(n) > bytes - got) {
#ifdef SUPRAMATIC_HCP_ULP
                transport_failed = true;
#endif
                return false;
            }
            if (!allowed()) return false;
            budget.progress_ms = now_ms();
            got += static_cast<size_t>(n);
        }
        return true;
    }
};

struct Sha256Guard {
    mbedtls_sha256_context ctx{};
    Sha256Guard() { mbedtls_sha256_init(&ctx); }
    ~Sha256Guard() { mbedtls_sha256_free(&ctx); }
    Sha256Guard(const Sha256Guard&)            = delete;
    Sha256Guard& operator=(const Sha256Guard&) = delete;
};

// Keep the prefix, receive buffer and SHA context off the stack before esp_ota_end()
// runs RSA-3072 verification (adapted from daikin-altherma-esp32 stack/heap separation).
[[gnu::noinline]] bool receive_image(TransferState& st, uint8_t (&elf_out)[32],
                                     uint8_t (&digest_out)[32]) {
    uint8_t prefix[app_prefix_bytes]{};
    if (!st.read(prefix, sizeof(prefix))) return st.fail(st.receive_error);
    if (const auto* why =
            check_prefix(prefix, sizeof(prefix), esp_app_get_description()->version, st.mode
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
                         ,
                         active_ulp_contract()
#elif defined(SUPRAMATIC_HCP_ULP)
                         ,
                         nullptr
#endif
                             ,
                         st.rollback_target))
        return st.fail(why);
    if (st.offer && (field(prefix + 0x30, 32) != st.offered_version ||
                     std::memcmp(prefix + 0xb0, st.offer->elf.data(), st.offer->elf.size()) != 0))
        return st.fail("Application identity differs from the confirmed offer");
#ifdef SUPRAMATIC_HCP_ULP
    const bool allow_disconnected_ulp =
        ulp_update::eligibility(previous_restart) == ulp_update::Eligibility::Disconnected;
#else
    const bool allow_disconnected_ulp = false;
#endif
    if (st.offer &&
        !wait_stream_health_refresh(stream_heap_reserve_bytes, stream_largest_block_reserve_bytes,
                                    allow_disconnected_ulp)) {
        log_upload_health("post_prefix", stream_heap_reserve_bytes,
                          stream_largest_block_reserve_bytes, allow_disconnected_ulp);
        return st.fail("update_health", 503);
    }
#ifdef SUPRAMATIC_HCP_ULP
    // Separate retained-owner proof: no drive pause acknowledgement is invented.
    if (!ulp_update::begin(prefix + 0xb0, st.continuation_nonce, previous_restart))
        return st.fail("No valid ULP continuation proof; flash not started", 409);
#else
    (void)st.continuation_nonce;
    // UART needs a new drive receipt for each upload; an earlier probe is not a ticket.
    if (!acquire_hcp_pause() || !hcp_pause_valid())
        return st.fail("No valid HCP pause acknowledgement; flash not started", 409);
#endif
    st.guard_started = true;
    if (!st.allowed()) return st.fail("Update session lost before flash", 403);
    phase.store(Phase::Receiving);
    note("bus guard confirmed; receiving signed application");

    constexpr unsigned caps            = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const uint32_t     upload_min_free = st.offer ? stream_heap_reserve_bytes : heap_reserve_bytes;
    const uint32_t     upload_min_largest =
        st.offer ? stream_largest_block_reserve_bytes : largest_block_reserve_bytes;
    for (unsigned attempt = 0; attempt < 15; ++attempt) {
        if (!st.allowed()) return st.fail(st.receive_error, 409);
        const auto free_bytes = static_cast<uint32_t>(heap_caps_get_free_size(caps));
        const auto largest    = static_cast<uint32_t>(heap_caps_get_largest_free_block(caps));
        update_op_min(op_min_free, free_bytes);
        update_op_min(op_min_largest, largest);
        if (headroom_ok(free_bytes, largest, upload_min_free, upload_min_largest)) break;
        if (attempt == 14) return st.fail("Insufficient internal heap for firmware upload", 503);
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    trace_ota_memory("before_begin");
    if (esp_ota_begin(st.next, OTA_WITH_SEQUENTIAL_WRITES, &st.handle) != ESP_OK)
        return st.fail("Inactive slot could not be opened", 503);
    st.started = true;
    if (!st.allowed()) return st.fail(st.receive_error, 409);

    Sha256Guard sha;
    if (mbedtls_sha256_starts(&sha.ctx, 0) != 0 ||
        mbedtls_sha256_update(&sha.ctx, prefix, sizeof(prefix)) != 0 ||
        esp_ota_write(st.handle, prefix, sizeof(prefix)) != 0)
        return st.fail("Application write failed", 503);
    received.store(sizeof(prefix));
    uint8_t buffer[1024]{};
    while (received.load() < st.length) {
        const auto count =
            std::min<size_t>(sizeof(buffer), static_cast<size_t>(st.length - received.load()));
        if (!st.read(buffer, count)) return st.fail(st.receive_error);
        if (mbedtls_sha256_update(&sha.ctx, buffer, count) != 0 ||
            esp_ota_write(st.handle, buffer, count) != 0)
            return st.fail("Application write failed", 503);
        received.fetch_add(count);
        vTaskDelay(pdMS_TO_TICKS(1)); // the lower-priority owner must keep publishing health
    }
    if (mbedtls_sha256_finish(&sha.ctx, digest_out) != 0) return st.fail("Image hash failed", 503);
    if (st.offer && std::memcmp(digest_out, st.offer->sha256.data(), st.offer->sha256.size()) != 0)
        return st.fail("Application digest differs from the confirmed offer");
    std::memcpy(elf_out, prefix + 0xb0, 32);
    return true;
}

TransferResult transfer(StableInput input, size_t length, UploadMode mode,
                        uint32_t continuation_nonce, const char* session, Authorized authorized,
                        const StableImage* offer = nullptr, bool rollback_previous_slot = false,
                        bool inhibit_held = false) {
    InputOwner input_owner{input};
    struct InhibitOwner {
        bool owned{};
        ~InhibitOwner() {
            if (owned) {
                release_update_inhibit();
                activity.store(0);
            }
        }
        void dismiss() noexcept { owned = false; }
    };
    InhibitOwner inhibit_owner{inhibit_held};
    if (!authorized || !authorized(session)) return {403, "Invalid update session"};
    if (!input.read || (offer && !input.close)) return {400, "Invalid update source"};
    const bool legacy = mode == UploadMode::DisconnectedBench;
    if (rollback_previous_slot && (offer || legacy)) return {409, "Invalid OTA rollback mode"};
    std::string_view offered_version;
    if (offer) {
        offered_version =
            field(reinterpret_cast<const uint8_t*>(offer->version), sizeof(offer->version));
        const auto offered = version(offered_version);
        if (!offered.valid || offered.channel != ReleaseChannel::Stable || !continuation_nonce)
            return {400, "Invalid stable offer or continuation nonce"};
    }
    if (length < 8192 || length > slot_bytes) return {413, "Application does not fit OTA slot"};
    if (legacy && !bench_quiet(read_hcp_observation()))
        return {409, "Legacy bench client requires disconnected HCP; reload the UI"};
    const uint32_t min_free = offer ? stream_heap_reserve_bytes : heap_reserve_bytes;
    const uint32_t min_largest =
        offer ? stream_largest_block_reserve_bytes : largest_block_reserve_bytes;
#ifdef SUPRAMATIC_HCP_ULP
    const bool allow_disconnected_ulp =
        ulp_update::eligibility(previous_restart) == ulp_update::Eligibility::Disconnected;
#else
    const bool allow_disconnected_ulp = false;
#endif
    const char* blocked = admission_block(true, min_free, min_largest, inhibit_held);
    if (offer && blocked && same(blocked, "update_health") &&
        wait_stream_health_refresh(min_free, min_largest, allow_disconnected_ulp))
        blocked = admission_block(true, min_free, min_largest, inhibit_held);
    if (blocked) {
        if (same(blocked, "update_health"))
            log_upload_health("admission", min_free, min_largest, allow_disconnected_ulp);
        return {same(blocked, "update_health") ? 503 : 409, blocked};
    }
    const auto* running = esp_ota_get_running_partition();
    const auto* next    = esp_ota_get_next_update_partition(nullptr);
    if (!safe_slots(running, next) || next->size < length)
        return {409, "inactive_slot_unavailable"};
    esp_app_desc_t inactive_desc{};
    RollbackTarget rollback_target{};
    if (rollback_previous_slot) {
        esp_ota_img_states_t inactive_state{};
        const auto           state_err = esp_ota_get_state_partition(next, &inactive_state);
        const bool state_ok = (state_err == ESP_OK && (inactive_state == ESP_OTA_IMG_VALID ||
                                                       inactive_state == ESP_OTA_IMG_UNDEFINED)) ||
                              state_err == ESP_ERR_NOT_FOUND;
        if (!state_ok || esp_ota_get_partition_description(next, &inactive_desc) != ESP_OK)
            return {409, "previous_slot_unavailable"};
        const auto prev_version = field(reinterpret_cast<const uint8_t*>(inactive_desc.version),
                                        sizeof(inactive_desc.version));
        const auto prev         = version(prev_version);
        if (!prev.valid || prev.channel != ReleaseChannel::Stable)
            return {409, "previous_slot_unavailable"};
        rollback_target = {prev_version, inactive_desc.app_elf_sha256};
    }
    if (!inhibit_held) {
        for (unsigned attempt = 0;; ++attempt) {
            unsigned idle = 0;
            if (activity.compare_exchange_strong(idle, 2)) break;
            if (idle != 1 || attempt >= 25) return {409, "Management or update busy"};
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        // The acknowledgement retires a poll already in flight on the other core. Checking busy()
        // once before processing a poll cannot establish this ordering with flash writes.
        if (!acquire_update_inhibit()) {
            release_update_inhibit();
            activity.store(0);
            return {503, "Bus owner did not acknowledge update inhibition"};
        }
        inhibit_owner.owned = true;
    }
    const TransferQuiesceGuard quiesce;
    monitor_abort.store(false);
    phase.store(Phase::AwaitingPause);
    received.store(0);
    total.store(length);
    op_min_free.store(UINT32_MAX, std::memory_order_relaxed);
    op_min_largest.store(UINT32_MAX, std::memory_order_relaxed);
    note("validating prefix; bus guard required before flash");
    trace_ota_memory("upload_start");

    const auto    begin = now_ms();
    TransferState st{input,
                     length,
                     mode,
                     legacy,
                     continuation_nonce,
                     session,
                     authorized,
                     offer,
                     offered_version,
                     next,
                     rollback_previous_slot ? &rollback_target : nullptr};
    st.budget = {begin, begin};

    auto reject = [&](const char* why, int status = 400) -> TransferResult {
        const bool flash_closed = !st.started || esp_ota_abort(st.handle) == ESP_OK;
#ifdef SUPRAMATIC_HCP_ULP
        if (st.guard_started && !(st.transport_failed && flash_closed && authorized(session) &&
                                  !monitor_abort.load() && ulp_update::retryable()))
            ulp_update::failed();
#else
        (void)flash_closed;
#endif
        input_owner.close();
        ticket.magic       = 0;
        retained_bus.magic = 0;
        note(why);
        phase.store(Phase::Rejected);
        inhibit_owner.dismiss();
        release_update_inhibit();
        activity.store(0);
        diagnostics::print("OTA upload=rejected reason=%s\n", why);
        return {status, why};
    };

    uint8_t target_elf[32]{}, digest[32]{};
    if (!receive_image(st, target_elf, digest)) return reject(st.reject_reason, st.reject_status);

    input_owner.close(); // Release TLS resources before SDK RSA signature verification.
    if (offer && !st.allowed()) return reject(st.receive_error, 409);

    trace_ota_memory("before_verify");
    bool verify_allowed = true;
    if (!wait_for_verification_headroom(
            [&] {
                verify_allowed = st.allowed();
                return verify_allowed;
            },
            20)) {
        if (!verify_allowed) return reject(st.receive_error);
        return reject("Insufficient internal heap for signature verification", 503);
    }

    // IDF validates image structure and the RSA-PSS signature against the running signed app.
    const auto valid = esp_ota_end(st.handle);
    st.started       = false;
    trace_ota_memory("after_verify");
    if (valid != ESP_OK) return reject("Application signature or image verification failed");
    vTaskDelay(pdMS_TO_TICKS(10)); // let the owner publish after RSA verification
    if (!st.allowed()) return reject("Update session or bench admission lost", 403);
    if (!update_guard_held()) return reject("HCP update guard lost before boot selection", 409);
    ticket.magic = legacy ? 0x534D4F54 : 0x534D4456;
    std::memcpy(ticket.elf, target_elf, 32);
    ticket.check       = ticket_crc();
    retained_bus.magic = 0x534D4255;
    std::memcpy(retained_bus.elf, ticket.elf, 32);
    // Once this installation has seen a drive, loss of protocol progress cannot turn it
    // into a disconnected bench and silently bypass the post-boot HCP check.
    retained_bus.require_protocol = read_hcp_observation().garage.bus_seen ? 1U : 0U;
    retained_bus.check            = report_crc(&retained_bus, offsetof(BusTicket, check));
    staged_partition              = next;
    static constexpr char hex[]   = "0123456789abcdef";
    portENTER_CRITICAL(&mux);
    for (size_t i = 0; i < 32; ++i) {
        image_sha[2 * i]     = hex[digest[i] >> 4];
        image_sha[2 * i + 1] = hex[digest[i] & 15];
    }
    image_sha[64] = 0;
    portEXIT_CRITICAL(&mux);
    note("verified; restarting into OTA probation");
    phase.store(Phase::Rebooting);
    reboot_at.store(now_ms() + 1500);
    diagnostics::print("OTA upload=verified bytes=%u next=%s\n",
                       static_cast<unsigned>(received.load()), next->label);
    inhibit_owner.dismiss();
    return {202, "Verified; restarting into OTA probation"};
}

int read_lan_body(void* context, uint8_t* output, size_t count) {
    const int n =
        httpd_req_recv(static_cast<httpd_req_t*>(context), reinterpret_cast<char*>(output), count);
    if (n == HTTPD_SOCK_ERR_TIMEOUT) return StableInput::timeout;
    return n < 0 ? -1 : n;
}
} // namespace

int upload(httpd_req_t* req, const char* session, Authorized authorized) {
    if (!authorized(session)) return respond(req, 403, "Invalid update session");
    char confirmation[16]{}, mode[24]{}, type[48]{};
    if (httpd_req_get_hdr_value_str(req, "X-Confirm-OTA", confirmation, sizeof(confirmation)) !=
            ESP_OK ||
        !same("UPDATE", confirmation))
        return respond(req, 400, "Explicit update confirmation required");
    const bool development =
        httpd_req_get_hdr_value_str(req, "X-OTA-Mode", mode, sizeof(mode)) == ESP_OK &&
        same("development", mode);
    const bool legacy =
        !development &&
        httpd_req_get_hdr_value_str(req, "X-OTA-Bench", mode, sizeof(mode)) == ESP_OK &&
        same("disconnected", mode);
    if (!development && !legacy)
        return respond(req, 409, "Explicit development update mode required");
    uint32_t continuation_nonce = 0;
#ifdef SUPRAMATIC_HCP_ULP
    char guard[24]{}, nonce[9]{};
    if (!development ||
        httpd_req_get_hdr_value_str(req, "X-OTA-Guard", guard, sizeof(guard)) != ESP_OK ||
        !same("ulp-continuation", guard) || httpd_req_get_hdr_value_len(req, "X-ULP-Nonce") != 8 ||
        httpd_req_get_hdr_value_str(req, "X-ULP-Nonce", nonce, sizeof(nonce)) != ESP_OK)
        return respond(req, 409, "Explicit retained-ULP development trial required");
    for (unsigned i = 0; i < 8; ++i) {
        const char c = nonce[i];
        const int  n = c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1);
        if (n < 0) return respond(req, 400, "Invalid continuation nonce");
        continuation_nonce = (continuation_nonce << 4U) | static_cast<uint32_t>(n);
    }
    if (!continuation_nonce) return respond(req, 400, "Nonzero continuation nonce required");
#endif
    if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
        !same("application/octet-stream", type))
        return respond(req, 415, "Expected binary application");
    bool rollback_previous_slot = false;
    if (httpd_req_get_hdr_value_len(req, "X-OTA-Rollback") > 0) {
        char rollback[20]{};
        if (!development ||
            httpd_req_get_hdr_value_str(req, "X-OTA-Rollback", rollback, sizeof(rollback)) !=
                ESP_OK ||
            !same("previous-slot", rollback))
            return respond(req, 409, "Invalid OTA rollback mode");
        rollback_previous_slot = true;
    }
    const auto result =
        transfer({req, read_lan_body, nullptr}, req->content_len,
                 legacy ? UploadMode::DisconnectedBench : UploadMode::Development,
                 continuation_nonce, session, authorized, nullptr, rollback_previous_slot);
    return respond(req, result.status, result.message);
}

#if defined(SUPRAMATIC_STABLE_OTA) && defined(SUPRAMATIC_HCP_ULP)
const char* begin_stable_inhibit() {
    if (!boot_ok.load() || !acquire_management_for_probe(1)) return "busy";
    const auto before = read_hcp_observation();
    const auto count  = before.counters.crc_errors;
    const auto now    = static_cast<uint64_t>(esp_timer_get_time());
    const bool live_ready =
        ulp_update::crc_ready(before, now) && ulp::restart_ready(before, now, count);
    const bool disconnected =
        !live_ready && !flash_probe::faulted() && ulp_update::disconnected_ready(before, now);
    if (!live_ready && !disconnected) {
        end_management();
        return "update_blocked";
    }
    activity.store(2);
    const bool acquired = acquire_update_inhibit();
    auto       after    = read_hcp_observation();
    if (acquired && live_ready) {
        for (unsigned i = 0; i < 20 && !after.transport.ulp.inhibited; ++i) {
            vTaskDelay(pdMS_TO_TICKS(1));
            after = read_hcp_observation();
        }
    }
    const auto after_us = static_cast<uint64_t>(esp_timer_get_time());
    const bool guard_ok =
        live_ready ? (after.transport.ulp.inhibited &&
                      after.transport.ulp.cookie == before.transport.ulp.cookie &&
                      ulp::restart_ready(after, after_us, count))
                   : (after.transport.ulp.cookie == before.transport.ulp.cookie &&
                      ulp_update::disconnected_ready(after, after_us) &&
                      after.counters.accepted_requests == before.counters.accepted_requests &&
                      after.counters.status_polls == before.counters.status_polls &&
                      after.counters.scan_polls == before.counters.scan_polls &&
                      after.transport.replies == before.transport.replies);
    if (!acquired || !guard_ok) {
        release_update_inhibit();
        activity.store(0);
        return "update_blocked";
    }
    return nullptr;
}

void end_stable_inhibit() {
    release_update_inhibit();
    activity.store(0);
}

bool install_stable(StableInput input, const StableImage& image, uint32_t nonce,
                    const char* session, Authorized authorized, bool inhibit_held) {
    return transfer(input, image.size, UploadMode::Development, nonce, session, authorized, &image,
                    false, inhibit_held)
               .status == 202;
}

bool stream_probe_health() {
    const bool allow_disconnected = ulp_update::disconnected_ready();
    if (wait_stream_health_refresh(stream_heap_reserve_bytes, stream_largest_block_reserve_bytes,
                                   allow_disconnected))
        return true;
    log_upload_health("probe_stream", stream_heap_reserve_bytes, stream_largest_block_reserve_bytes,
                      allow_disconnected);
    return false;
}

const uint8_t* running_ulp_contract() { return active_ulp_contract(); }
#endif
} // namespace supramatic::ota
