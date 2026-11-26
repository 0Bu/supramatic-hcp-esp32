// SPDX-License-Identifier: AGPL-3.0-only
// Exercise the production backend with address-checked flash and continuity faults.
#include "../main/ulp_flash_probe.cpp"
#include <cassert>
#include <vector>
using namespace supramatic;
namespace f = supramatic::ulp::flash;
extern "C" {
f::Receipt hcp_ulp_flash_receipt{};
}
namespace {
uint64_t             now_ms;
uint32_t             configured, physical;
unsigned             writes, erases;
bool                 overlap, fail_write, fail_erase, corrupt_readback, interrupted_continuity;
bool                 trace_enabled, fail_read;
uint32_t             erase_delay_ms;
esp_reset_reason_t   reset_reason;
GarageObservation    observation;
esp_app_desc_t       app{};
esp_partition_t      partition{0x380000, 0x400000, "ota_1"};
std::vector<uint8_t> data(f::bytes);
} // namespace
const esp_app_desc_t* esp_app_get_description() { return &app; }
esp_reset_reason_t    esp_reset_reason() { return reset_reason; }
int64_t               esp_timer_get_time() { return now_ms * 1000; }
GarageObservation     supramatic::read_hcp_observation() { return observation; }
bool                  supramatic::syslog::configured() { return trace_enabled; }
namespace supramatic::diagnostics {
void capture(std::string_view) {}
} // namespace supramatic::diagnostics
esp_err_t esp_flash_get_size(void*, uint32_t* out) {
    *out = configured;
    return ESP_OK;
}
esp_err_t esp_flash_get_physical_size(void*, uint32_t* out) {
    *out = physical;
    return ESP_OK;
}
esp_partition_iterator_t esp_partition_find(int, int, const char*) { return &partition; }
const esp_partition_t*   esp_partition_get(esp_partition_iterator_t) {
    partition.size = overlap ? 0x380001 : 0x380000;
    return &partition;
}
void                     esp_partition_iterator_release(esp_partition_iterator_t) {}
esp_partition_iterator_t esp_partition_next(esp_partition_iterator_t) { return nullptr; }
void      address(uint32_t at, uint32_t n) { assert(at >= f::start && n && at <= 0x800000 - n); }
esp_err_t esp_flash_read(void*, void* out, uint32_t at, uint32_t n) {
    address(at, n);
    if (fail_read) return ESP_FAIL;
    std::memcpy(out, data.data() + at - f::start, n);
    if (corrupt_readback && writes) static_cast<uint8_t*>(out)[0] ^= 1;
    return ESP_OK;
}
esp_err_t esp_flash_write(void*, const void* in, uint32_t at, uint32_t n) {
    address(at, n);
    assert(n == f::chunk);
    ++writes;
    if (fail_write) return ESP_FAIL;
    std::memcpy(data.data() + at - f::start, in, n);
    return ESP_OK;
}
esp_err_t esp_flash_erase_region(void*, uint32_t at, uint32_t n) {
    address(at, n);
    assert(n == f::sector && at % n == 0);
    ++erases;
    if (fail_erase) return ESP_FAIL;
    now_ms += erase_delay_ms;
    std::memset(data.data() + at - f::start, 255, n);
    return ESP_OK;
}
void fresh() {
    now_ms += 10;
    observation.published_us = observation.garage.last_bus_us = observation.garage.last_state_us =
        now_ms * 1000;
    observation.garage.last_broadcast_us = now_ms * 1000;
    observation.garage.last_error_us = observation.garage.last_position_us = now_ms * 1000;
    observation.transport.ulp.last_status_us                               = now_ms * 1000;
    ++observation.counters.status_polls;
    if (interrupted_continuity) ++observation.transport.ulp.rx_timing_errors;
}
void reset(uint32_t crc_count = 0) {
    using namespace flash_probe;
    now_ms     = 1000;
    configured = physical = 0x800000;
    writes = erases = 0;
    overlap = fail_write = fail_erase = corrupt_readback = interrupted_continuity = false;
    fail_read                                                                     = false;
    reset_reason                                                                  = ESP_RST_POWERON;
    trace_enabled                                                                 = false;
    erase_delay_ms                                                                = 0;
    data.assign(f::bytes, 255);
    observation                           = {};
    observation.responder_ready           = true;
    observation.garage.bus_seen           = true;
    observation.garage.state              = DoorState::Closed;
    observation.garage.raw_feedback_valid = true;
    observation.garage.state_valid = observation.garage.position_valid = true;
    observation.garage.actuator_error_valid                            = true;
    observation.garage.position_200                                    = 0;
    observation.transport.ulp                                          = {true, true, 7, 1, 320};
    observation.transport.ulp.control_epoch                            = 1;
    observation.transport.ulp.inhibited                                = true;
    observation.transport.ulp.max_status_gap_ticks                     = 21030;
    observation.counters.scan_polls                                    = 1;
    observation.counters.crc_errors                                    = crc_count;
    fresh();
    requested.store(0);
    running.store(false);
    transfer = {};
    next_log = 0;
    initialize();
    assert(available());
    assert(queue(123, crc_count));
    assert(!queue(124));
}
unsigned run() {
    for (unsigned i = 0; i < 20000; ++i) {
        fresh();
        if (auto r = flash_probe::poll()) return r;
    }
    assert(false);
    return 0;
}
int main() {
    for (const bool enabled : {false, true}) {
        reset();
        trace_enabled                             = enabled;
        observation.transport.ulp.report_sampling = {900, 80, 9, 600001, enabled};
        erase_delay_ms                            = 600;
        assert(run() == 2);
        assert(hcp_ulp_flash_receipt.error == f::Continuity && writes > 0 && erases == 1);
        assert(flash_probe::continuity_mask.load() == 1);
        const auto before = writes + erases;
        assert(flash_probe::poll() == 0 && writes + erases == before && !flash_probe::queue(456));
        diagnostics::LogWindow window;
        assert(diagnostics::ram_log.window(window));
        bool exact_failure = false, sampled_ages = false, sampled_reader = false;
        for (uint64_t n = window.first; n && n <= window.last; ++n) {
            diagnostics::LogEntry entry;
            assert(diagnostics::ram_log.read(n, entry));
            if (std::strstr(entry.text, "ULP_FLASH_CONTINUITY")) {
                assert(enabled);
                assert(std::strstr(entry.text,
                                   "mask=1 ready_mask=2 point=2 step_us=600000 io=3 io_us=600000"));
                exact_failure = true;
            }
            if (std::strstr(entry.text, "ULP_FLASH_SAMPLE")) {
                assert(enabled);
                assert(!std::strstr(entry.text, "..."));
                sampled_ages = true;
            }
            if (std::strstr(entry.text, "ULP_FLASH_REPORT")) {
                assert(enabled);
                assert(std::strstr(entry.text, "reads=900 failures=80 streak=9 age_us=600001"));
                sampled_reader = true;
            }
        }
        assert(exact_failure == enabled && sampled_ages == enabled && sampled_reader == enabled);
    }
    {
        // A future worker sample must still fail closed, with its original timestamps.
        reset();
        trace_enabled = true;
        f::Receipt r{};
        r.cookie                 = observation.transport.ulp.cookie;
        r.scans                  = observation.counters.scan_polls;
        r.gap                    = observation.transport.ulp.max_status_gap_ticks;
        observation.published_us = now_ms * 1000 + 1;
        flash_probe::Driver driver;
        assert(!driver.alive(r) && flash_probe::continuity_mask.load() == 1);
        assert(writes == 0 && erases == 0);
    }
    {
        // Largest possible counters and masks fit the real HTTP response allocation.
        reset();
        std::memset(&flash_probe::published, 255, sizeof(flash_probe::published));
        flash_probe::continuity_mask.store(UINT32_MAX);
        char       body[512]{};
        const auto length = flash_probe::status_json(body, sizeof(body));
        assert(length > 0 && static_cast<size_t>(length) < sizeof(body));
        assert(std::strstr(body, "\"continuity_mask\":4294967295"));
    }
    reset(1);
    assert(run() == 1);
    assert(writes == f::bytes / f::chunk * f::passes && erases == f::bytes / f::sector * f::passes);
    assert(hcp_ulp_flash_receipt.written == 4194304 && hcp_ulp_flash_receipt.verified == 4194304);
    assert(hcp_ulp_flash_receipt.erased == 4194304 && hcp_ulp_flash_receipt.restored);
    assert(f::valid(hcp_ulp_flash_receipt) && !flash_probe::available());
    for (auto b : data) assert(b == 255);
    char json[512]{};
    assert(flash_probe::status_json(json, sizeof(json)) > 0);
    assert(std::strstr(json, "\"ota_enabled\":false") && std::strstr(json, "\"state\":6"));
    reset_reason = ESP_RST_SW;
    flash_probe::initialize();
    assert(!flash_probe::available());
    reset(1);
    ++observation.counters.crc_errors;
    assert(run() == 2 && hcp_ulp_flash_receipt.error == f::Continuity);
    assert(writes == 0 && erases == 0);
    for (unsigned scenario = 0; scenario < 7; ++scenario) {
        reset();
        if (scenario == 0) overlap = true;
        if (scenario == 1) physical = 0x400000;
        if (scenario == 2) data.back() = 0;
        if (scenario == 3) fail_write = true;
        if (scenario == 4) corrupt_readback = true;
        if (scenario == 5) fail_erase = true;
        if (scenario == 6) interrupted_continuity = true;
        assert(run() == 2);
        const unsigned before_w = writes, before_e = erases;
        assert(flash_probe::poll() == 0 && !flash_probe::queue(456));
        assert(writes == before_w && erases == before_e);
        if (scenario < 3 || scenario == 6) assert(writes == 0 && erases == 0);
        reset_reason = ESP_RST_SW;
        flash_probe::initialize();
        assert(!flash_probe::available() && flash_probe::faulted());
    }
    reset();
    fresh();
    flash_probe::poll();
    assert(f::active(hcp_ulp_flash_receipt));
    reset_reason = ESP_RST_SW;
    flash_probe::initialize();
    assert(hcp_ulp_flash_receipt.state == f::Failed &&
           hcp_ulp_flash_receipt.error == f::Interrupted);
    assert(!flash_probe::available() && flash_probe::faulted() && writes == 0 && erases == 0);
    reset();
    fresh();
    flash_probe::poll();
    ++now_ms;
    now_ms += 300001;
    fresh();
    assert(flash_probe::poll() == 2 && writes == 0 && erases == 0);
    reset();
    fail_read = true;
    assert(run() == 2 && hcp_ulp_flash_receipt.error == f::Io);
    assert(!f::recoverable(hcp_ulp_flash_receipt) && !flash_probe::queue(456, 0, true));
    assert(writes == 0 && erases == 0);
    reset();
    data.front() = data.back() = 0;
    assert(run() == 2 && f::recoverable(hcp_ulp_flash_receipt) && flash_probe::faulted());
    assert(!flash_probe::queue(123, 0, true)); // Same recovery nonce is not replayed.
    assert(flash_probe::queue(456, 0, true));
    fresh();
    assert(flash_probe::poll() == 0 && hcp_ulp_flash_receipt.state == f::Cleaning);
    reset_reason = ESP_RST_SW;
    flash_probe::initialize();
    assert(f::recoverable(hcp_ulp_flash_receipt) && flash_probe::faulted());
    assert(flash_probe::queue(789, 0, true) && run() == 1);
    assert(!flash_probe::faulted() && hcp_ulp_flash_receipt.restored);
    for (const auto b : data) assert(b == 255);
    std::puts(
        "ULP product flash: address confinement, 4 MiB readback/restoration, overlap/size/dirty "
        "refusals, I/O/continuity faults and retained interruption passed");
}
