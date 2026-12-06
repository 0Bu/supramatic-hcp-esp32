// SPDX-License-Identifier: MIT
#include "diagnostics.hpp"
#include "logic/mcp.hpp"
#include "hcp_bus_esp32.hpp"
#include "syslog.hpp"
#include "esp_app_desc.h"
#include "esp_core_dump.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/task.h"
#include <cassert>
#include <cstring>
#include <fstream>
#include <map>
#include <string>

namespace {
std::string                        scenario, response, response_type;
std::map<std::string, std::string> headers;
unsigned       checks{}, image_reads{}, summaries{}, installs{}, chunks{}, ends{};
unsigned       memory_reads{};
bool           syslog_enabled{};
int64_t        now_us = 10'000'000;
vprintf_like_t hook{};
constexpr char test_digest[] = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
int            console(const char*, va_list) { return 7; }
void           sdk_log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    assert(hook(format, args) == 7);
    va_end(args);
}
} // namespace
vprintf_like_t esp_log_set_vprintf(vprintf_like_t replacement) {
    ++installs;
    hook = replacement;
    return console;
}
int64_t            esp_timer_get_time() { return now_us; }
esp_reset_reason_t esp_reset_reason() {
    return scenario == "retained" ? ESP_RST_POWERON : ESP_RST_PANIC;
}
const esp_app_desc_t* esp_app_get_description() {
    static esp_app_desc_t app{"test"};
    if (scenario != "running_digest_unset")
        for (unsigned i = 0; i < 32; ++i) app.app_elf_sha256[i] = static_cast<uint8_t>(i);
    return &app;
}
void esp_app_get_elf_sha256(char* destination, size_t size) {
    std::snprintf(destination, size, "running-elf");
}
size_t heap_caps_get_free_size(unsigned flags) {
    assert(flags == 3);
    ++memory_reads;
    if (scenario == "heartbeat_race") {
        now_us += 2000;
        supramatic::diagnostics::sample_owner_stack();
    }
    return 100000;
}
size_t heap_caps_get_minimum_free_size(unsigned flags) {
    assert(flags == 3);
    ++memory_reads;
    return 80000;
}
size_t heap_caps_get_largest_free_block(unsigned flags) {
    assert(flags == 3);
    ++memory_reads;
    return 60000;
}
UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task) {
    assert(task == nullptr);
    return 1234;
}
namespace supramatic {
namespace syslog {
bool configured() { return syslog_enabled; }
} // namespace syslog
GarageObservation read_hcp_observation() {
    GarageObservation result{};
    if (scenario == "fractional") {
        result.responder_ready = result.garage.bus_seen = true;
        result.published_us = result.garage.last_bus_us = static_cast<uint64_t>(now_us);
    }
    return result;
}
} // namespace supramatic
const esp_partition_t* esp_partition_find_first(int type, int subtype, const char* label) {
    assert(type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_DATA_COREDUMP &&
           label == nullptr);
    static const esp_partition_t partition{0x20000};
    return scenario == "partition_missing" ? nullptr : &partition;
}
esp_err_t esp_partition_read(const esp_partition_t* partition, size_t offset, void* output,
                             size_t bytes) {
    assert(partition && offset == 0 && bytes == 4);
    if (scenario == "header_error") return ESP_FAIL;
    const uint32_t size = scenario == "none" ? UINT32_MAX : scenario == "invalid_length" ? 0 : 4096;
    std::memcpy(output, &size, bytes);
    return ESP_OK;
}
esp_err_t esp_core_dump_image_check() {
    ++checks;
    if (scenario == "none") {
        assert(false);
        return ESP_ERR_INVALID_SIZE;
    }
    if (scenario == "invalid_length") return ESP_ERR_INVALID_SIZE;
    if (scenario == "corrupt") return ESP_ERR_INVALID_CRC;
    if (scenario == "read_error") return ESP_FAIL;
    return ESP_OK;
}
esp_err_t esp_core_dump_image_get(size_t* address, size_t* bytes) {
    ++image_reads;
    *address = 0x60000;
    *bytes   = scenario == "oversize" ? 0x20001 : 4096;
    return scenario == "image_error" ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_core_dump_get_summary(esp_core_dump_summary_t* summary) {
    ++summaries;
    if (scenario == "summary_error") return ESP_FAIL;
    // Neither field should leak adjacent memory if its terminator is missing.
    std::memset(summary->exc_task, 'T', sizeof(summary->exc_task));
    std::memcpy(summary->app_elf_sha256, test_digest, sizeof(test_digest));
    if (scenario == "foreign") summary->app_elf_sha256[63] = 'e';
    if (scenario == "legacy_prefix") summary->app_elf_sha256[9] = '\0';
    if (scenario == "legacy_foreign_prefix") {
        summary->app_elf_sha256[0] = 'f';
        summary->app_elf_sha256[9] = '\0';
    }
    if (scenario == "bad_digest") summary->app_elf_sha256[6] = 'g';
    if (scenario == "unterminated_digest") summary->app_elf_sha256[64] = 'a';
    if (scenario == "zero_digest") std::memset(summary->app_elf_sha256, '0', 64);
    summary->exc_pc            = 0x42001000;
    summary->exc_bt_info.depth = 2;
    summary->exc_bt_info.bt[0] = 0x42001000;
    summary->exc_bt_info.bt[1] = 0x42002000;
    return ESP_OK;
}
esp_err_t httpd_resp_set_type(httpd_req_t*, const char* value) {
    response_type = value;
    return ESP_OK;
}
esp_err_t httpd_resp_set_hdr(httpd_req_t*, const char* key, const char* value) {
    headers[key] = value;
    return ESP_OK;
}
esp_err_t httpd_resp_send_chunk(httpd_req_t*, const char* data, ssize_t bytes) {
    if (!data) {
        assert(bytes == 0);
        ++ends;
        return ESP_OK;
    }
    ++chunks;
    if (scenario == "send_error") return ESP_FAIL;
    assert(bytes >= 0 && bytes <= 512);
    response.append(data, static_cast<size_t>(bytes));
    return ESP_OK;
}
int main(int argc, char** argv) {
    assert(argc == 3);
    scenario = argv[1];
    if (scenario == "fractional") ++now_us;
    using namespace supramatic::diagnostics;
    initialize();
    initialize();
    if (scenario == "valid") {
        LogWindow before{}, after{};
        assert(ram_log.window(before));
        trace_memory("before_matter");
        assert(memory_reads == 0 && ram_log.window(after) && after.last == before.last);
        syslog_enabled = true;
        trace_memory("hap_session_open");
        assert(memory_reads == 3 && ram_log.window(after) && after.last == before.last + 1);
        LogEntry event{};
        assert(ram_log.read(after.last, event) && event.uptime_ms == 10'000);
        assert(std::strcmp(event.text, "MEMORY_STAGE stage=hap_session_open uptime_ms=10000 "
                                       "free=100000 minimum=80000 largest=60000") == 0);
        syslog_enabled = false;
    }
    const unsigned expected_checks =
        scenario == "none" || scenario == "header_error" || scenario == "partition_missing" ? 0 : 1;
    assert(checks == expected_checks && installs == 1);
    if (scenario == "none" || scenario == "corrupt" || scenario == "read_error" ||
        scenario == "invalid_length" || scenario == "partition_missing" ||
        scenario == "header_error")
        assert(image_reads == 0 && summaries == 0);
    sdk_log("I (100) wifi: station password=must-not-appear\n");
    sdk_log("I (100) wifi: message containing ) homekit: must-not-appear\n");
    sdk_log("I (100) matter: onboarding MT:Y.K9042C00KA0648G00 mt-secret\n");
    sdk_log("E (100) homekit: safe error %d\n", 42);
    sdk_log("E (101) matter: State persistence failed; no erase or restart\n");
    sample_owner_stack();
    now_us += 700'000;
    httpd_req_t            request;
    supramatic::mcp::RpcId mcp_id{};
    mcp_id.kind       = supramatic::mcp::RpcIdKind::Number;
    mcp_id.number     = 42;
    const auto result = send_mcp_report(&request, mcp_id);
    if (scenario == "send_error")
        assert(result == ESP_FAIL && chunks == 1 && ends == 0);
    else {
        assert(result == ESP_OK && ends == 1 && response_type == "application/json");
        assert(headers["Cache-Control"] == "no-store" &&
               headers["X-Content-Type-Options"] == "nosniff");
        assert(response.find("must-not-appear") == std::string::npos);
        assert(response.find("mt-secret") == std::string::npos);
        assert(response.find("Y.K9042C00KA0648G00") == std::string::npos);
        assert(response.find("safe error 42") != std::string::npos);
        assert(response.find("matter: State persistence failed") != std::string::npos);
        assert(response.find("{\"jsonrpc\":\"2.0\",\"id\":42,\"result\":{\"content\":[{\"type\":"
                             "\"text\",\"text\":\"{\\\"schema\\\":1") != std::string::npos);
        assert(response.find("\"}],\"isError\":false}}") != std::string::npos);
        std::ofstream(argv[2]) << response;
    }
    assert(checks == expected_checks); // no repeated flash scan on HTTP polls
    std::printf("Production diagnostics: %s passed\n", argv[1]);
}
