#include "monitoring.hpp"
// SPDX-License-Identifier: MIT
#include "matter_store.hpp"
#include "board_profile.hpp"
#include "esp_log.h"
#include "freertos/semphr.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <string>
#include <vector>
struct ChipError {
    uint32_t value{};
    uint32_t AsInteger() const { return value; }
    bool     operator!=(const ChipError& other) const { return value != other.value; }
};
constexpr ChipError      CHIP_NO_ERROR{};
std::vector<std::string> fault_logs;
namespace supramatic::diagnostics {
void print(const char* format, ...) {
    char    line[160]{};
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    fault_logs.emplace_back(line);
}
} // namespace supramatic::diagnostics
namespace {
uint64_t  clock_ms = 100;
unsigned  restarts{}, saves{};
int       button_level = 1;
esp_err_t save_error{};
} // namespace
using gpio_num_t = int;
int gpio_get_level(gpio_num_t pin) {
    assert(pin == supramatic::board::button_gpio);
    return button_level;
}
void esp_restart() { ++restarts; }
namespace chip::DeviceLayer {
struct Platform {
    int                             error{};
    std::vector<void (*)(intptr_t)> queued;
    ChipError                       ScheduleWork(void (*work)(intptr_t)) {
        if (error) return {static_cast<uint32_t>(error)};
        queued.push_back(work);
        return CHIP_NO_ERROR;
    }
} platform;
Platform& PlatformMgr() { return platform; }
} // namespace chip::DeviceLayer
namespace supramatic::matter_setup {
Config                   config, stored;
std::atomic<bool>        running{};
std::atomic<bool>        fault{};
std::atomic<const char*> fault_reason{"none"};
std::atomic<uint32_t>    fault_code{};
std::atomic<bool>        light_report_queued{}, code_report_queued{};
uint64_t                 next_light_report{}, next_code_report{};
std::atomic<bool>        commissioned{}, last_fabric_removed{}, commissioning_window_open{};
std::atomic<bool>        handoff_recovery_reboot{};
char                     cached_qr[128]{}, cached_manual[32]{};
StaticSemaphore_t        pairing_mutex_storage{};
SemaphoreHandle_t        pairing_mutex{};
unsigned                 code_generations{};
unsigned                 light_reports{}, closure_reports{}, code_reports{};
// Must never be reached from get_pairing_codes: code generation belongs to the CHIP task.
void      update_pairing_codes() { ++code_generations; }
uint64_t  now_ms() { return clock_ms; }
esp_err_t save_config(const Config& value) {
    ++saves;
    if (save_error) return save_error;
    assert(valid(value));
    stored = value;
    return ESP_OK;
}
void network_diagnostics() {}
void print_codes(intptr_t) { ++code_reports; }
void report_light(intptr_t) { ++light_reports; }
void report_closure(intptr_t) { ++closure_reports; }
#include "handoff_methods.inc"
void reset() {
    config          = {};
    config.passcode = 27'841'359;
    config.salt[0]  = 1;
    seal(config);
    stored  = config;
    running = true;
    fault   = false;
    fault_reason.store("none");
    fault_code.store(0);
    light_report_queued = code_report_queued = false;
    light_reports = closure_reports = code_reports = 0;
    fault_logs.clear();
    next_light_report = next_code_report = 0;
    commissioned                         = true;
    last_fabric_removed                  = false;
    handoff_recovery_reboot.store(false);
    clock_ms = 100;
    restarts = saves            = 0;
    save_error                  = ESP_OK;
    button_level                = 1;
    chip::DeviceLayer::platform = {};
    std::memset(cached_qr, 0, sizeof(cached_qr));
    std::memset(cached_manual, 0, sizeof(cached_manual));
    pairing_mutex    = xSemaphoreCreateMutexStatic(&pairing_mutex_storage);
    code_generations = 0;
    commissioning_window_open.store(false);
}
} // namespace supramatic::matter_setup
using namespace supramatic::matter_setup;
int main() {
    {
        // A stalled CHIP consumer must not accumulate repeated periodic jobs.
        reset();
        auto& queue = chip::DeviceLayer::platform.queued;
        for (unsigned i = 0; i < 100; ++i) {
            poll(true);
            clock_ms += 500;
        }
        assert(queue.size() == 1 && light_report_queued && !fault && light_reports == 0);
        auto callback = queue.front();
        queue.clear();
        callback(0);
        assert(!light_report_queued && light_reports == 1);
        poll(true);
        assert(queue.size() == 1 && light_report_queued);

        reset();
        commissioned.store(false);
        for (unsigned i = 0; i < 100; ++i) {
            poll(true);
            clock_ms += 5000;
        }
        assert(queue.size() == 1 && code_report_queued && code_reports == 0);
        callback = queue.front();
        queue.clear();
        callback(0);
        assert(!code_report_queued && code_reports == 1);
        poll(true);
        assert(queue.size() == 1 && code_report_queued);
    }
    {
        // Queue rejection still latches the original fault and preserves its
        // actual SDK code. It never retries a job or weakens the update guard.
        reset();
        chip::DeviceLayer::platform.error = 42;
        poll(true);
        assert(fault && !light_report_queued);
        assert(std::strcmp(error_reason(), "light_schedule") == 0 && error_code() == 42);
        assert(fault_logs.size() == 1 && fault_logs[0].find("code=42") != std::string::npos);
        chip::DeviceLayer::platform.error = 0;
        clock_ms += 10000;
        poll(true);
        assert(fault && chip::DeviceLayer::platform.queued.empty());
        record_fault("config_write", 123);
        assert(error_code() == 42 && fault_logs.size() == 1);

        reset();
        commissioned.store(false);
        chip::DeviceLayer::platform.error = 43;
        poll(true);
        assert(fault && !code_report_queued);
        assert(std::strcmp(error_reason(), "codes_schedule") == 0 && error_code() == 43);
    }
    reset();
    // 1. Authenticated HomeKit read does NOT trigger Matter auto-leave. Matter stays active.
    poll(true);
    clock_ms += 30'000;
    poll(true);
    assert(saves == 0);
    assert(commissioned.load() == true);
    assert(restarts == 0);

    // 2. Periodic light reports scheduled when commissioned
    clock_ms += 1000;
    poll(true);
    assert(next_light_report > clock_ms);

    // 3. UI unpair removes fabrics and updates state without restarting device
    commissioned = false;
    poll(true);
    assert(!commissioned.load());
    assert(restarts == 0);

    // 4. Periodic code reports scheduled when uncommissioned
    clock_ms += 6000;
    poll(true);
    assert(next_code_report > clock_ms);

    // 5. External last fabric removed updates state cleanly
    last_fabric_removed = true;
    poll(true);
    assert(!last_fabric_removed.load());
    assert(!commissioned.load());

    // 5b. Pending incomplete-handoff recovery restart pauses Matter polling cleanly.
    {
        reset();
        commissioned.store(false);
        handoff_recovery_reboot.store(true);
        clock_ms += 10'000;
        poll(true);
        assert(chip::DeviceLayer::platform.queued.empty() && !code_report_queued &&
               !light_report_queued && !fault);
    }

    // 6. Pairing codes come from the CHIP-task cache only. A closed window or an empty cache
    //    must never generate codes on the calling (HTTP) task.
    {
        char qr[128]{}, manual[32]{};
        commissioning_window_open.store(false);
        assert(!get_pairing_codes(qr, sizeof(qr), manual, sizeof(manual)));
        commissioning_window_open.store(true);
        assert(!get_pairing_codes(qr, sizeof(qr), manual, sizeof(manual)));
        assert(code_generations == 0);
        assert(xSemaphoreTake(pairing_mutex, pdMS_TO_TICKS(50)) == pdTRUE);
        std::snprintf(cached_qr, sizeof(cached_qr), "MT:Y.K9042C00KA0648G00");
        std::snprintf(cached_manual, sizeof(cached_manual), "34970112332");
        xSemaphoreGive(pairing_mutex);
        assert(get_pairing_codes(qr, sizeof(qr), manual, sizeof(manual)));
        assert(std::strcmp(qr, "MT:Y.K9042C00KA0648G00") == 0);
        assert(std::strcmp(manual, "34970112332") == 0);
        assert(code_generations == 0);
        SemaphoreHandle_t saved_mutex = pairing_mutex;
        pairing_mutex                 = nullptr;
        assert(!get_pairing_codes(qr, sizeof(qr), manual, sizeof(manual)));
        pairing_mutex = saved_mutex;
    }

    std::puts("Matter runtime: permanent coexistence, unpair, external removal and pairing-code "
              "cache passed");
    return 0;
}
