// SPDX-License-Identifier: MIT
// Actual supervisor task, storage, HTTP deadline and staged recovery against a deterministic SDK.
#include "monitoring.hpp"
#include "diagnostics.hpp"
#include "logic/diagnostic_report.hpp"
#include "hcp_bus_esp32.hpp"
#include "hap_backend.hpp"
#include "matter_setup.hpp"
#include "syslog.hpp"
#include "ota.hpp"
#include "esp_task_wdt.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "nvs.h"
#include <cassert>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
using namespace supramatic;
namespace {
uint64_t clock_ms{};
unsigned delays{}, stop_after{}, resets{}, commits{}, users{}, feeds{}, probes{}, aborts{},
    recovery_probes{};
unsigned heap_block = 32000, free_bytes = 64000, minimum_stack = 2000;
bool     owner_live = true, fail_commit{}, qualify{}, requested{}, acknowledged{}, lease = true;
bool     has_ledger{}, log_loaded{};
bool     trace_boot_heap{};
bool     manual_protocol{};
bool     ota_active{};
uint32_t manual_polls{}, manual_replies{};
unsigned log_polls{};
uint64_t last_syslog_poll_now{};
monitoring::RestartLedger   stored;
std::vector<TaskFunction_t> tasks;
struct Stop {};
void run(unsigned count) {
    stop_after = count;
    delays     = 0;
    try {
        tasks[0](nullptr);
    } catch (const Stop&) {}
}
std::string status() {
    std::string             text;
    diagnostics::JsonWriter writer(
        [](void* p, const char* s, size_t n) {
            static_cast<std::string*>(p)->append(s, n);
            return true;
        },
        &text);
    monitoring::report(writer);
    assert(writer.finish());
    return text;
}
} // namespace
#if CONFIG_SUPRAMATIC_MATTER_SETUP
namespace supramatic::matter_setup {
void probe() { ++probes; }
} // namespace supramatic::matter_setup
#endif
int64_t            esp_timer_get_time() { return clock_ms * 1000; }
esp_reset_reason_t esp_reset_reason() { return ESP_RST_POWERON; }
void               esp_restart() {
    ++resets;
    throw Stop{};
}
const esp_app_desc_t* esp_app_get_description() {
    static esp_app_desc_t app{};
    return &app;
}
size_t       heap_caps_get_free_size(unsigned) { return free_bytes; }
size_t       heap_caps_get_largest_free_block(unsigned) { return heap_block; }
size_t       heap_caps_get_minimum_free_size(unsigned) { return free_bytes; }
UBaseType_t  uxTaskGetStackHighWaterMark(TaskHandle_t) { return minimum_stack; }
TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t fn, const char*, uint32_t, void*,
                                           UBaseType_t, StackType_t*, StaticTask_t*, BaseType_t) {
    tasks.push_back(fn);
    return reinterpret_cast<void*>(tasks.size());
}
void vTaskDelay(TickType_t ticks) {
    clock_ms += ticks;
    if (owner_live) monitoring::beat(monitoring::Service::Owner);
    monitoring::beat(monitoring::Service::Bus);
    monitoring::beat(monitoring::Service::Io);
    monitoring::beat(monitoring::Service::Hap);
    monitoring::bus_progress(read_hcp_observation());
    ++delays;
    if (trace_boot_heap && delays == 2) heap_block = 27'648;
    if (delays >= stop_after) throw Stop{};
}
esp_err_t esp_task_wdt_reconfigure(const esp_task_wdt_config_t* config) {
    assert(config->timeout_ms == 60000 && !config->trigger_panic);
    return ESP_OK;
}
esp_err_t esp_task_wdt_init(const esp_task_wdt_config_t*) { return ESP_OK; }
esp_err_t esp_task_wdt_add_user(const char*, esp_task_wdt_user_handle_t* handle) {
    *handle = reinterpret_cast<void*>(++users);
    return ESP_OK;
}
esp_err_t esp_task_wdt_reset_user(esp_task_wdt_user_handle_t) {
    ++feeds;
    return ESP_OK;
}
esp_err_t nvs_open(const char* name, int, nvs_handle_t* handle) {
    assert(std::strcmp(name, "sm_health") == 0);
    *handle = 1;
    return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t, const char* key, void* data, size_t* size) {
    assert(std::strcmp(key, "ledger") == 0);
    if (!has_ledger) return ESP_ERR_NVS_NOT_FOUND;
    assert(*size == sizeof(stored));
    std::memcpy(data, &stored, sizeof(stored));
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t, const char*, const void* data, size_t size) {
    assert(size == sizeof(stored));
    std::memcpy(&stored, data, size);
    has_ledger = true;
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t) {
    ++commits;
    return fail_commit ? ESP_FAIL : ESP_OK;
}
void nvs_close(nvs_handle_t) {}
namespace supramatic {
GarageObservation read_hcp_observation() {
    GarageObservation o{};
    o.responder_ready    = true;
    o.published_us       = clock_ms * 1000;
    o.garage.bus_seen    = lease;
    o.garage.last_bus_us = clock_ms * 1000;
    o.counters.status_polls =
        manual_protocol ? manual_polls : static_cast<uint32_t>(clock_ms / 1000 + 1);
    o.transport.replies = manual_protocol ? manual_replies : o.counters.status_polls;
    return o;
}
bool request_update_inhibit() {
    requested = true;
    return true;
}
bool update_inhibit_acknowledged() { return acknowledged; }
namespace hap_backend {
void probe() { ++probes; }
} // namespace hap_backend
namespace syslog {
int  quiesces{};
bool configured() { return trace_boot_heap; }
bool configuration_loaded() { return log_loaded; }
void trace_hcp(const GarageObservation&, uint64_t, const char*, const uint8_t*, uint64_t) {}
void quiesce() { ++quiesces; }
void poll(bool, uint64_t now) {
    ++log_polls;
    last_syslog_poll_now = now;
}
} // namespace syslog
namespace ota {
bool try_fault_recovery(const GarageObservation&) {
    ++recovery_probes;
    return qualify;
}
bool fault_recovery_ready(const GarageObservation&) { return qualify; }
bool try_management() { return !requested; }
void end_management() {}
void request_monitor_abort() { ++aborts; }
bool transfer_active() noexcept { return ota_active; }
} // namespace ota
} // namespace supramatic
int main(int argc, char** argv) {
    const bool storage_failure = argc > 1 && std::strcmp(argv[1], "storage-failure") == 0;
    const bool blocked         = argc > 1 && std::strcmp(argv[1], "unqualified") == 0;
    const bool heap_fault      = argc > 1 && std::strcmp(argv[1], "heap") == 0;
    const bool budget_cap      = argc > 1 && std::strcmp(argv[1], "budget") == 0;
    const bool protocol_case   = argc > 1 && std::strcmp(argv[1], "protocol") == 0;
    monitoring::start();
    monitoring::start();
    assert(tasks.size() == 2 && users == 4);
    if (budget_cap) {
        stored.count = 3;
        stored.check = monitoring::checksum(stored);
        has_ledger   = true;
    }
    monitoring::storage_ready();
    monitoring::network_up(true);
    monitoring::beat(monitoring::Service::Owner);
    monitoring::beat(monitoring::Service::Bus);
    monitoring::beat(monitoring::Service::Io);
    run(2);
    assert(status().find("\"history\"") == std::string::npos);
    assert(status().find("\"trend_delta\":") != std::string::npos);
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    // The boot trace observes the reserve crossing without setting a watchdog fault.
    diagnostics::LogWindow boot_log{};
    trace_boot_heap = true;
    heap_block      = 15'872;
    run(4);
    assert(diagnostics::ram_log.window(boot_log));
    unsigned heap_records{};
    for (auto sequence = boot_log.first; sequence <= boot_log.last; ++sequence) {
        diagnostics::LogEntry entry{};
        assert(diagnostics::ram_log.read(sequence, entry));
        if (std::strncmp(entry.text, "BOOT_HEAP", 9) != 0) continue;
        ++heap_records;
        assert(std::strstr(entry.text, heap_records == 1 ? "state=low" : "state=recovered"));
        assert(std::strstr(entry.text, heap_records == 1 ? "largest=15872" : "largest=27648"));
    }
    assert(heap_records == 2 && !monitoring::inhibited());
    trace_boot_heap = false;
#endif
    if (protocol_case) {
        const auto baseline = static_cast<uint32_t>(clock_ms / 1000 + 1);
        manual_protocol     = true;
        manual_polls        = baseline + 1;
        manual_replies      = baseline;
        run(2);
        manual_replies = baseline + 1;
        run(4);
        assert(!monitoring::inhibited()); // Split poll/TX publication still proves progress.
        run(7);
        assert(monitoring::inhibited()); // Task heartbeats cannot replace drive replies.
        assert(status().find("\"fault_mask\":1024") != std::string::npos);
        ++manual_polls;
        ++manual_replies;
        run(2);
        assert(!monitoring::inhibited() && !resets);
        clock_ms += 60001;
        for (auto service : {monitoring::Service::Owner, monitoring::Service::Bus,
                             monitoring::Service::Io, monitoring::Service::Hap})
            monitoring::beat(service, true);
        assert(monitoring::inhibited()); // A stale supervisor cannot rely on its old fault mask.
        return 0;
    }
    if (budget_cap) {
        assert(monitoring::degraded());
        run(605);
        monitoring::maintenance();
        assert(stored.count == 0 && !monitoring::degraded());
        return 0;
    }
    assert(!monitoring::inhibited() &&
           status().find("\"ledger_trusted\":true") != std::string::npos);
    assert(!monitoring::probation_ready()); // No fabricated samples for idle or unstarted tasks.
    monitoring::expect(monitoring::Service::Hap);
    for (auto service : {monitoring::Service::Owner, monitoring::Service::Bus,
                         monitoring::Service::Io, monitoring::Service::Hap})
        monitoring::beat(service, true);
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    assert(!monitoring::probation_ready()); // HAP success cannot stand in for CHIP completion.
    monitoring::expect(monitoring::Service::Matter);
    monitoring::beat(monitoring::Service::Matter, true);
#endif
    assert(monitoring::probation_ready());
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    // Transfer quiesce suspends io_task Matter/HAP probes without triggering a supervisor fault
    // or fabricating completions, and real stalls still trip once quiesce ends.
    ota_active = true;
    run(130);
    assert(!monitoring::inhibited() && resets == 0);
    assert(status().find("\"fault_mask\":0") != std::string::npos);
    assert(status().find("\"name\":\"matter\",\"expected\":true,\"completions\":1,") !=
           std::string::npos);
    ota_active = false;
    run(20);
    assert(monitoring::inhibited());
    assert(status().find("\"fault_mask\":8") != std::string::npos);
    monitoring::beat(monitoring::Service::Matter, true);
    run(2);
    assert(!monitoring::inhibited());
#endif
    minimum_stack = 0;
    monitoring::beat(monitoring::Service::Owner, true);
    assert(!monitoring::probation_ready());
    assert(status().find("\"stack_minimum\":0") != std::string::npos);
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    return 0; // The other executable continues the independent fault/recovery scenarios.
#endif
    {
        monitoring::HttpOperation operation(false);
        clock_ms += 15001;
        assert(operation.expired());
        run(1);
    }
    assert(aborts > 0); // No direct writer abort or foreign slot cleanup.
    // Run the actual IO task while the owner makes no progress; no copied producer logs.
    owner_live = false;
    log_loaded = true;
    stop_after = 1;
    delays     = 0;
    try {
        tasks[1](nullptr);
    } catch (const Stop&) {}
    assert(log_polls == 1 && probes > 0);
    // io_task must pass the full 64-bit uptime clock to syslog::poll() across the 32-bit
    // millisecond wrap (~49.7 days) so syslog's 64-bit send deadline never stalls permanently.
    {
        const auto saved_clock = clock_ms;
        clock_ms               = (1ULL << 32) - 50;
        stop_after             = 2;
        delays                 = 0;
        try {
            tasks[1](nullptr);
        } catch (const Stop&) {}
        assert(last_syslog_poll_now == (1ULL << 32) + 50);
        clock_ms = saved_clock;
    }
    // Active OTA transfer quiesces io_task probes and syslog forwarding while keeping Io beat
    // alive.
    ota_active                 = true;
    const auto probes_before   = probes;
    const auto logs_before     = log_polls;
    const auto quiesces_before = syslog::quiesces;
    clock_ms += 5000;
    stop_after = 1;
    delays     = 0;
    try {
        tasks[1](nullptr);
    } catch (const Stop&) {}
    assert(probes == probes_before && log_polls == logs_before &&
           syslog::quiesces == quiesces_before + 1);
    // Active OTA excuses HeapWatch from raising a critical heap fault.
    owner_live = true;
    heap_block = 2048;
    run(365);
    assert(!monitoring::inhibited());
    ota_active = false;
    heap_block = 32000;
    owner_live = false;
    if (heap_fault) {
        owner_live = true;
        heap_block = 4095;
    }
    run(heap_fault
            ? 365
            : 130); // Persistent actual owner stall, while the independent monitor still runs.
    assert(monitoring::inhibited() && feeds > 100);
    GarageObservation obs{};
    monitoring::recovery_tick(obs);
    assert(!requested && !resets && recovery_probes == 1); // Missing qualification holds.
    if (blocked) {
        assert(!commits);
        return 0;
    }
    qualify = true;
    clock_ms += 500;
    monitoring::recovery_tick(obs);
    assert(!requested && !resets && recovery_probes == 1); // Stage-0 retries are throttled for 1 s.
    clock_ms += 500;
    monitoring::recovery_tick(obs);
    assert(requested && !resets && !commits && recovery_probes == 2);
    monitoring::recovery_tick(obs);
    assert(!commits); // No wait on the same bus task.
    acknowledged = true;
    fail_commit  = storage_failure;
    monitoring::recovery_tick(obs);
    assert(commits == 1 && !resets);
    clock_ms += 500;
    try {
        monitoring::recovery_tick(obs);
    } catch (const Stop&) {}
    assert(resets == (storage_failure ? 0U : 1U));
    for (unsigned i = 0; i < 3; ++i) monitoring::recovery_tick(obs);
    assert(commits == 1 &&
           stored.count == 1); // No retry/credit refund, even if commit was ambiguous.
    std::puts("Monitoring runtime: independent progress, real zero stack, deadline, qualification, "
              "neutral ACK and checked persistent budget passed");
}
