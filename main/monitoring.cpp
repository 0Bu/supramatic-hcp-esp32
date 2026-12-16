// SPDX-License-Identifier: MIT
#include "monitoring.hpp"
#include "diagnostics.hpp"
#include "logic/diagnostic_report.hpp"
#include "hcp_bus_esp32.hpp"
#include "hap_backend.hpp"
#include "matter_setup.hpp"
#include "syslog.hpp"
#include "ota.hpp"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include <atomic>
#include <cstdio>
#include <cstring>

namespace supramatic::monitoring {
namespace {
struct Slot {
    std::atomic<uint32_t>                   at{}, sequence{}, minimum{UINT32_MAX};
    std::atomic<bool>                       expected{}, failed{};
    std::atomic<esp_task_wdt_user_handle_t> native{};
};
Slot                  slots[service_count];
std::atomic<bool>     started{}, online{}, storage_ok{}, limited{}, recovering{}, monitor_failed{};
std::atomic<bool>     io_quiesced{}, io_quiesce_exhausted{};
std::atomic<uint32_t> faults{}, stack_warnings{}, restart_count{}, reset_cause{}, recovery_stage{};
std::atomic<uint32_t> free_heap{}, largest_heap{}, heap_minimum{}, heap_critical_ms{};
std::atomic<int32_t>  heap_change{};
std::atomic<bool>     healthy_retirement{};
std::atomic<uint32_t> http_ticket{}, http_started{}, http_budget{}, http_active{};
std::atomic<uint32_t> drive_progress_at{};
std::atomic<bool>     drive_progress_seen{}, drive_feedback_fresh{};
uint32_t              boot_at{};
RestartLedger ledger; // Only boot setup owner, healthy maintenance or exclusive recovery writes.
StaticTask_t  supervisor_storage, io_storage;
constexpr uint32_t supervisor_bytes = 4096, io_bytes = 5120;
StackType_t        supervisor_stack[supervisor_bytes / sizeof(StackType_t)];
StackType_t        io_stack[io_bytes / sizeof(StackType_t)];
uint64_t           uptime_ms() { return static_cast<uint64_t>(esp_timer_get_time()) / 1000; }
uint32_t           now_ms() { return static_cast<uint32_t>(uptime_ms()); }
void               ram(const char* text) {
    if (syslog::configured()) diagnostics::ram_log.append(text, uptime_ms());
}
bool save(const RestartLedger& next) {
    nvs_handle_t handle{};
    if (nvs_open("sm_health", NVS_READWRITE, &handle) != ESP_OK) return false;
    auto error = nvs_set_blob(handle, "ledger", &next, sizeof(next));
    if (error == ESP_OK) error = nvs_commit(handle);
    RestartLedger check{};
    size_t        bytes = sizeof(check);
    if (error == ESP_OK) error = nvs_get_blob(handle, "ledger", &check, &bytes);
    nvs_close(handle);
    return error == ESP_OK && bytes == sizeof(check) && valid(check) &&
           std::memcmp(&next, &check, sizeof(next)) == 0;
}
void io_task(void*) {
    uint32_t             next_probe{}, next_stack{};
    bool                 was_quiesced{};
    ota::OtaQuiesceState quiesce{};
    for (;;) {
        const auto now             = now_ms();
        const bool transfer_active = ota::transfer_active();
        const bool quiesced        = ota::ota_quiesce_step(quiesce, transfer_active);
        io_quiesced.store(quiesced, std::memory_order_release);
        io_quiesce_exhausted.store(ota::ota_quiesce_exhausted(quiesce, transfer_active),
                                   std::memory_order_release);
        if (quiesced) {
            if (!was_quiesced && syslog::configuration_loaded()) syslog::quiesce();
        } else {
            if (was_quiesced) {
                for (auto service : {Service::Hap, Service::Matter}) {
                    auto& slot = slots[static_cast<size_t>(service)];
                    if (!slot.expected.load(std::memory_order_acquire)) continue;
                    slot.at.store(now, std::memory_order_release);
                    if (const auto handle = slot.native.load())
                        (void)esp_task_wdt_reset_user(handle);
                }
                next_probe = now;
            }
            if (elapsed(now, next_probe) < 0x80000000U) {
                next_probe = now + 5000;
                // These calls may depend on lwIP/CHIP. They never run on the supervisor.
                hap_backend::probe();
                matter_setup::probe();
            }
            if (syslog::configuration_loaded()) {
                const auto* app         = esp_app_get_description();
                const auto  observation = read_hcp_observation();
                const auto  precise     = static_cast<uint64_t>(esp_timer_get_time());
                const auto  precise_ms  = precise / 1000;
                syslog::trace_hcp(observation, precise_ms, app->version, app->app_elf_sha256,
                                  precise);
                syslog::poll(online.load(), precise_ms);
            }
        }
        was_quiesced      = quiesced;
        const bool sample = elapsed(now, next_stack) < 0x80000000U;
        if (sample) next_stack = now + 1000;
        beat(Service::Io, sample);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
void supervisor_task(void*) {
    HeapWatch  heap;
    HeapTrend  trend;
    Continuity unhealthy, healthy;
    uint32_t   next_trend{}, next_log{}, previous_faults{}, previous_sample = now_ms();
    bool       boot_heap_low{}, was_quiesced{};
    for (;;) {
        const auto uptime = static_cast<uint64_t>(esp_timer_get_time()) / 1000;
        const auto now    = static_cast<uint32_t>(uptime);
        beat(Service::Supervisor, true);
        const auto available = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const auto block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        free_heap.store(available);
        largest_heap.store(block);
        heap_minimum.store(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        // Reuse the supervisor's samples to capture startup reserve transitions even with no
        // HTTP client. This is evidence only and never changes admission or restart decisions.
        if (uptime < 60'000 && online.load() && syslog::configured()) {
            const bool low = block < ota::largest_block_reserve_bytes;
            if (low != boot_heap_low) {
                boot_heap_low = low;
                char line[144]{};
                std::snprintf(line, sizeof(line),
                              "BOOT_HEAP state=%s uptime_ms=%u free=%u largest=%u",
                              low ? "low" : "recovered", static_cast<unsigned>(now),
                              static_cast<unsigned>(available), static_cast<unsigned>(block));
                ram(line);
            }
        }
        const bool transfer_quiesced =
            io_quiesced.load(std::memory_order_acquire) ||
            (ota::transfer_active() && !io_quiesce_exhausted.load(std::memory_order_acquire));
        if (transfer_quiesced || was_quiesced) {
            // io_task suspends HAP and Matter probes during OTA/scratch-flash transfers.
            // Keep their probe timestamps and native WDT handles current while quiesced
            // (and for one supervisor cycle on exit) without fabricating completions.
            for (auto service : {Service::Hap, Service::Matter}) {
                auto& slot = slots[static_cast<size_t>(service)];
                if (!slot.expected.load(std::memory_order_acquire)) continue;
                slot.at.store(now, std::memory_order_release);
                if (const auto handle = slot.native.load()) (void)esp_task_wdt_reset_user(handle);
            }
        }
        was_quiesced = transfer_quiesced;
        uint32_t mask{}, stacks{};
        for (size_t i = 0; i < service_count; ++i) {
            const auto& slot = slots[i];
            if (!slot.expected.load(std::memory_order_acquire)) continue;
            const auto delta = elapsed(now, slot.at.load(std::memory_order_acquire));
            const auto age   = delta < 0x80000000U ? delta : 0;
            if (slot.failed.load() || age > service_limit(static_cast<Service>(i))) mask |= 1U << i;
            const auto minimum = slot.minimum.load();
            if (minimum != UINT32_MAX && minimum < 1024) stacks |= 1U << i;
        }
        if (http_expired()) mask |= 1U << 8;
        if (elapsed(now, previous_sample) > 3000) heap = {};
        previous_sample = now;
        if (heap.observe(now, block, ota::transfer_active())) mask |= 1U << 9;
        heap_critical_ms.store(heap.armed ? elapsed(now, heap.since) : 0);
        // A stopped supervisor cannot turn a missed sampling interval into an earned reset.

        // Ten minutes of actual callbacks, loop progress AND real bus progress, not just uptime.
        // The HCP worker publishes progress from real LP replies. Keep its full snapshot
        // off this task's stack; a fresh task heartbeat alone cannot renew drive health.
        const bool seen      = drive_progress_seen.load(std::memory_order_acquire);
        const auto delta     = elapsed(now, drive_progress_at.load(std::memory_order_acquire));
        const auto drive_age = delta < 0x80000000U ? delta : 0;
        if (seen && drive_age > 5000) mask |= 1U << 10;
        const bool persistent = unhealthy.observe(now, mask != 0, 60000);
        faults.store(mask, std::memory_order_release);
        stack_warnings.store(stacks);
        if (mask & (1U << 8)) ota::request_monitor_abort();
        if (!recovering.load()) reset_cause.store(persistent ? mask : 0);
        const bool good = seen && drive_age < 3000 && drive_feedback_fresh.load() && !mask &&
                          !stacks && available >= 16384 && block >= 8192 && online.load();
        if (healthy.observe(now, good, 600000))
            healthy_retirement.store(true);
        else
            healthy_retirement.store(false);
        if (elapsed(now, next_trend) < 0x80000000U) {
            next_trend = now + 30000;
            trend.append(available, block);
            heap_change.store(trend.change());
        }
        if (mask != previous_faults || elapsed(now, next_log) < 0x80000000U) {
            previous_faults = mask;
            next_log        = now + 30000;
            char line[256]{};
            std::snprintf(line, sizeof(line),
                          "SUPERVISOR faults=0x%03x stack_low=0x%02x heap=%u largest=%u trend=%ld "
                          "restart_count=%u limited=%u recovery=%u",
                          static_cast<unsigned>(mask), static_cast<unsigned>(stacks),
                          static_cast<unsigned>(available), static_cast<unsigned>(block),
                          static_cast<long>(trend.change()),
                          static_cast<unsigned>(restart_count.load()), limited.load() ? 1U : 0U,
                          static_cast<unsigned>(recovery_stage.load()));
            ram(line);
            if (mask && syslog::configured()) {
                for (size_t i = 0; i < service_count; ++i) {
                    const auto& slot = slots[i];
                    if (!(mask & (1U << i))) continue;
                    std::snprintf(line, sizeof(line),
                                  "WATCHDOG service=%s age_ms=%u completions=%u stack=%u",
                                  name(static_cast<Service>(i)),
                                  static_cast<unsigned>(elapsed(now, slot.at.load())),
                                  static_cast<unsigned>(slot.sequence.load()),
                                  static_cast<unsigned>(slot.minimum.load()));
                    ram(line);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
} // namespace
void expect(Service service) {
    auto& slot = slots[static_cast<size_t>(service)];
    // Each service has one registering task; callbacks may subsequently complete on another.
    if (slot.expected.load(std::memory_order_acquire)) return;
    slot.at.store(now_ms());
    esp_task_wdt_user_handle_t handle{};
    if (esp_task_wdt_add_user(name(service), &handle) == ESP_OK) slot.native.store(handle);
    slot.expected.store(true, std::memory_order_release);
}
void beat(Service service, bool sample_stack) {
    auto& slot = slots[static_cast<size_t>(service)];
    slot.at.store(now_ms(), std::memory_order_release);
    slot.failed.store(false);
    slot.sequence.fetch_add(1);
    if (sample_stack) {
        const auto sample  = uxTaskGetStackHighWaterMark(nullptr);
        auto       minimum = slot.minimum.load();
        while (sample < minimum && !slot.minimum.compare_exchange_weak(minimum, sample)) {}
    }
    if (const auto handle = slot.native.load()) (void)esp_task_wdt_reset_user(handle);
}
void bus_progress(const GarageObservation& observation) {
    // Only the bus owner writes these baselines. Retain them until BOTH counters advance,
    // including when request receipt and completed transmission appear in separate snapshots.
    static uint32_t polls{}, replies{}, cookie{};
    const auto      current_cookie = observation.transport.ulp.cookie;
    if (current_cookie != cookie) {
        cookie = current_cookie;
        polls = replies = 0;
        drive_progress_seen.store(false, std::memory_order_release);
    }
    const auto now_us = static_cast<uint64_t>(esp_timer_get_time());
    const bool fresh  = bus_contact_fresh(observation, now_us);
    drive_feedback_fresh.store(fresh, std::memory_order_release);
    if (observation.transport.ulp.enabled) {
        const auto status = observation.transport.ulp.last_status_us;
        if (fresh && observation_fresh(status != 0, status, now_us, bus_max_age_us)) {
            drive_progress_at.store(static_cast<uint32_t>(status / 1000),
                                    std::memory_order_release);
            drive_progress_seen.store(true, std::memory_order_release);
        }
    } else if (fresh && observation.counters.status_polls != polls &&
               observation.transport.replies != replies) {
        polls   = observation.counters.status_polls;
        replies = observation.transport.replies;
        drive_progress_at.store(static_cast<uint32_t>(now_us / 1000), std::memory_order_release);
        drive_progress_seen.store(true, std::memory_order_release);
    }
}
void fault(Service service) { slots[static_cast<size_t>(service)].failed.store(true); }
void network_up(bool up) { online.store(up); }
bool http_expired() {
    const auto ticket     = http_active.load(std::memory_order_acquire);
    const auto elapsed_ms = elapsed(now_ms(), http_started.load());
    const auto budget     = http_budget.load();
    return ticket && ticket == http_active.load(std::memory_order_acquire) &&
           elapsed_ms < 0x80000000U && elapsed_ms > budget;
}
bool service_fault() {
    const auto& supervisor = slots[static_cast<size_t>(Service::Supervisor)];
    const auto  age        = elapsed(now_ms(), supervisor.at.load(std::memory_order_acquire));
    return faults.load(std::memory_order_acquire) != 0 ||
           (supervisor.expected.load() && age < 0x80000000U &&
            age > service_limit(Service::Supervisor));
}
bool probation_ready() {
    if (monitor_failed.load() || recovering.load() || !storage_ok.load() || service_fault())
        return false;
    const auto now = now_ms();
    for (size_t i = 0; i < service_count; ++i) {
        const auto service = static_cast<Service>(i);
#if !CONFIG_SUPRAMATIC_MATTER_SETUP
        if (service == Service::Matter) continue;
#endif
        const auto& slot = slots[i];
        const auto  age  = elapsed(now, slot.at.load(std::memory_order_acquire));
        if (!slot.expected.load() || !slot.sequence.load() || !slot.native.load() ||
            slot.failed.load() || slot.minimum.load() == UINT32_MAX || slot.minimum.load() < 1024 ||
            (age < 0x80000000U && age > service_limit(service)))
            return false;
    }
    return true;
}
bool degraded() { return limited.load() || recovering.load() || monitor_failed.load(); }
bool inhibited() { return degraded() || service_fault(); }
void start() {
    if (started.exchange(true)) return;
    boot_at = now_ms();
    // Panic resets are deliberately disabled: only the checked HCP-preserving actor may reset.
    esp_task_wdt_config_t config{};
    config.timeout_ms     = 60000;
    config.idle_core_mask = 3;
    config.trigger_panic  = false;
    auto error            = esp_task_wdt_reconfigure(&config);
    if (error == ESP_ERR_INVALID_STATE) error = esp_task_wdt_init(&config);
    if (error != ESP_OK) ram("SUPERVISOR native_watchdog=unavailable");
    expect(Service::Owner);
    expect(Service::Bus);
    expect(Service::Io);
    expect(Service::Supervisor);
    if (!xTaskCreateStaticPinnedToCore(supervisor_task, "health", supervisor_bytes, nullptr, 3,
                                       supervisor_stack, &supervisor_storage, 1)) {
        fault(Service::Supervisor);
        monitor_failed.store(true);
    }
    if (!xTaskCreateStaticPinnedToCore(io_task, "health_io", io_bytes, nullptr, 2, io_stack,
                                       &io_storage, 0)) {
        fault(Service::Io);
        monitor_failed.store(true);
    }
}
void storage_ready() {
    nvs_handle_t  handle{};
    auto          error = nvs_open("sm_health", NVS_READONLY, &handle);
    RestartLedger loaded{};
    loaded.check = checksum(loaded);
    if (error == ESP_OK) {
        size_t bytes = sizeof(loaded);
        error        = nvs_get_blob(handle, "ledger", &loaded, &bytes);
        nvs_close(handle);
        if (error == ESP_ERR_NVS_NOT_FOUND) {
            loaded       = {};
            loaded.check = checksum(loaded);
            error        = ESP_OK;
        } else if (error == ESP_OK && (bytes != sizeof(loaded) || !valid(loaded)))
            error = ESP_FAIL;
    } else if (error == ESP_ERR_NVS_NOT_FOUND)
        error = ESP_OK;
    if (error != ESP_OK) {
        storage_ok.store(false);
        ram("SUPERVISOR ledger=untrusted reset=disabled");
        return;
    }
    ledger           = loaded;
    const auto reset = esp_reset_reason();
    if (reset == ESP_RST_PANIC || reset == ESP_RST_TASK_WDT || reset == ESP_RST_INT_WDT ||
        reset == ESP_RST_WDT) {
        if (ledger.count < 3) {
            charge(ledger, 1U << 12);
            if (!save(ledger)) {
                storage_ok.store(false);
                return;
            }
        }
    }
    restart_count.store(ledger.count);
    limited.store(ledger.count >= 3);
    storage_ok.store(true);
}
void maintenance() {
    if (!storage_ok.load() || !healthy_retirement.load() || !restart_count.load() ||
        recovering.load())
        return;
    const ota::ManagementGuard guard(true);
    if (!guard || !healthy_retirement.load()) return;
    auto next  = ledger;
    next.count = next.cause = 0;
    next.check              = checksum(next);
    if (!save(next)) {
        storage_ok.store(false);
        return;
    }
    ledger = next;
    restart_count.store(0);
    limited.store(false);
    ram("SUPERVISOR ledger=retired observed_health_ms=600000");
}
void recovery_tick(const GarageObservation& observation) {
    // Sole HCP HP worker. Never call acquire_update_inhibit() here: it waits on this worker.
    static uint32_t since{}, next_attempt{};
    static bool     attempt_throttled{};
    auto            stage = recovery_stage.load();
    if (!stage) {
        const auto now = now_ms();
        if (!reset_cause.load() || limited.load() || !storage_ok.load() ||
            elapsed(now, boot_at) < 120000) {
            attempt_throttled = false;
            return;
        }
        if (attempt_throttled && elapsed(now, next_attempt) >= 0x80000000U) return;
        if (!ota::try_fault_recovery(observation)) {
            next_attempt      = now + 1000;
            attempt_throttled = true;
            return;
        }
        attempt_throttled = false;
        recovering.store(true);
        since = now;
        if (!request_update_inhibit()) {
            recovery_stage.store(4);
            return;
        }
        recovery_stage.store(1);
        return;
    }
    if (stage == 1) {
        if (!update_inhibit_acknowledged()) {
            if (elapsed(now_ms(), since) > 5000) recovery_stage.store(4);
            return;
        }
        if (!ota::fault_recovery_ready(observation)) {
            recovery_stage.store(4);
            return;
        }
        auto next = ledger;
        if (!charge(next, reset_cause.load()) || !save(next)) {
            storage_ok.store(false);
            recovery_stage.store(4);
            return;
        }
        ledger = next;
        restart_count.store(next.count);
        ram("SUPERVISOR recovery=charged bus=neutral action=software_restart");
        since = now_ms();
        recovery_stage.store(2);
        return;
    }
    if (stage == 2 && elapsed(now_ms(), since) >= 300) {
        if (!update_inhibit_acknowledged() || !ota::fault_recovery_ready(observation)) {
            recovery_stage.store(4);
            return;
        }
        recovery_stage.store(3);
        esp_restart();
    }
    // Failed or ambiguous recovery stays neutral. No retry, borrowed receipt or budget refund.
}
HttpOperation::HttpOperation(bool ota) {
    ticket = http_ticket.fetch_add(1) + 1;
    if (!ticket) ticket = http_ticket.fetch_add(1) + 1;
    http_started.store(now_ms());
    http_budget.store(ota ? 310000 : 15000);
    http_active.store(ticket, std::memory_order_release);
}
HttpOperation::~HttpOperation() {
    uint32_t expected = ticket;
    http_active.compare_exchange_strong(expected, 0);
}
bool HttpOperation::expired() const {
    return http_active.load() == ticket &&
           elapsed(now_ms(), http_started.load()) > http_budget.load();
}

void report(diagnostics::JsonWriter& out) {
    out.format("{\"fault_mask\":%u,\"stack_warning_mask\":%u,\"limited\":%s,\"recovery_stage\":%u,"
               "\"restart_count\":%u,\"ledger_trusted\":%s,\"native_panic_reset\":false,\"heap\":{"
               "\"free\":%u,\"minimum\":%u,\"largest\":%u,\"critical_ms\":%u,\"trend_delta\":%ld}",
               static_cast<unsigned>(faults.load()), static_cast<unsigned>(stack_warnings.load()),
               limited.load() ? "true" : "false", static_cast<unsigned>(recovery_stage.load()),
               static_cast<unsigned>(restart_count.load()), storage_ok.load() ? "true" : "false",
               static_cast<unsigned>(free_heap.load()), static_cast<unsigned>(heap_minimum.load()),
               static_cast<unsigned>(largest_heap.load()),
               static_cast<unsigned>(heap_critical_ms.load()),
               static_cast<long>(heap_change.load()));
    out.text(",\"services\":[");
    for (size_t i = 0; i < service_count; ++i) {
        const auto& slot = slots[i];
        out.format("%s{\"name\":\"%s\",\"expected\":%s,\"completions\":%u,\"age_ms\":%u,\"stack_"
                   "minimum\":",
                   i ? "," : "", name(static_cast<Service>(i)),
                   slot.expected.load() ? "true" : "false",
                   static_cast<unsigned>(slot.sequence.load()),
                   static_cast<unsigned>(elapsed(now_ms(), slot.at.load())));
        if (slot.minimum.load() == UINT32_MAX)
            out.text("null");
        else
            out.format("%u", static_cast<unsigned>(slot.minimum.load()));
        out.format(",\"native_subscribed\":%s}", slot.native.load() ? "true" : "false");
    }
    out.text("]}");
}
} // namespace supramatic::monitoring
