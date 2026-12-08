// SPDX-License-Identifier: MIT
// Runs the production orchestration with scheduled jobs, HTTPS and flash replaced by adapters.
#include "ota_release.hpp"
#include "ota_release_source.hpp"
#include "diagnostics.hpp"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

using namespace supramatic;
namespace {
constexpr char                     session[]       = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr char                     other_session[] = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr auto                     nonce           = 0x12345678U;
const std::string                  offer_id(64, '1');
const std::string                  image_sha(64, '2');
const std::string                  image_elf(64, '3');
httpd_req_t                        request{};
std::map<std::string, std::string> headers;
std::string                        response;
int                                http_status{};
int64_t                            clock_us{};
constexpr size_t                   available_heap = 200000;
size_t                             free_heap{available_heap}, largest_heap{available_heap};
bool        permission{true}, management{}, fail_creation{}, empty_heap_after_open{};
bool        stream_floor_after_open{}, stream_low_largest_after_open{};
bool        image_open{}, ota_busy{}, incompatible_image{};
bool        stable_inhibited{}, inhibit_blocked{}, reject_install{};
const char* check_error{};
const char* probe_open_error{};
bool        probe_health_ok{true}, probe_read_fail{};
size_t      probe_image_size{32768}, probe_chunk_size{1024}, probe_bytes_served{};
size_t      probe_low_heap_after_bytes{}, probe_post_close_free{available_heap},
    probe_post_close_largest{available_heap};
bool           probe_low_largest_mid_stream{};
unsigned       probe_timeout_left{}, probe_health_calls{};
int64_t        probe_trickle_step_us{};
bool           saw_connection_close{};
unsigned       creates{}, fetches{}, opens{}, closes{}, writes{}, quiesce_depth{};
unsigned       writer_calls{}, delay_calls{}, release_management_after_delays{};
TaskFunction_t pending_worker{};
void*          pending_context{};

bool authorized(const char* token) { return permission && std::strcmp(token, session) == 0; }

void expect(int code, const std::string& content) {
    assert(http_status == code);
    if (code == 503) assert(saw_connection_close);
    assert(response.find(content) != std::string::npos);
}
void expect_memory_log(const std::string& stage, size_t free, size_t largest) {
    diagnostics::LogWindow window{};
    diagnostics::LogEntry  entry{};
    assert(diagnostics::ram_log.window(window) && diagnostics::ram_log.read(window.last, entry));
    assert(entry.text == "OTA stable=memory_refused stage=" + stage + " free=" +
                             std::to_string(free) + " largest=" + std::to_string(largest));
}
void status(const std::string& state, unsigned nonce_value = 0) {
    assert(ota::release::status(&request) == ESP_OK);
    expect(200, "\"state\":\"" + state + "\"");
    expect(200, "\"nonce\":" + std::to_string(nonce_value) + ",");
}
void run_worker() {
    const auto run     = pending_worker;
    void*      context = pending_context;
    assert(run && context);
    pending_worker  = nullptr;
    pending_context = nullptr;
    run(context);
    assert(!pending_worker && !pending_context && quiesce_depth == 0 && !stable_inhibited);
}
void check_available() {
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    expect(202, "\"ok\":true");
    status("checking");
    run_worker();
    status("available");
    expect(200, "\"offer\":\"" + offer_id + "\"");
    expect(200, "\"version\":\"0.7.59\"");
    expect(200, "\"sha256\":\"" + image_sha + "\"");
    expect(200, "\"elf\":\"" + image_elf + "\"");
    expect(200, "\"bytes\":8192");
}
void install_headers() {
    headers = {{"X-Confirm-OTA", "UPDATE"}, {"X-OTA-Offer", offer_id}, {"X-ULP-Nonce", "12345678"}};
}
int read_input(void*, uint8_t*, size_t) {
    assert(image_open);
    return 0;
}
int read_probe_input(void*, uint8_t* out, size_t count) {
    assert(image_open && ota::busy() && stable_inhibited && ota::transfer_active());
    if (probe_timeout_left > 0) {
        --probe_timeout_left;
        clock_us += 10000000;
        return ota::StableInput::timeout;
    }
    if (probe_trickle_step_us > 0) clock_us += probe_trickle_step_us;
    if (probe_read_fail) return -1;
    const size_t n = std::min(count, probe_chunk_size);
    std::memset(out, 0xaa, n);
    probe_bytes_served += n;
    if (probe_low_heap_after_bytes && probe_bytes_served >= probe_low_heap_after_bytes) {
        if (probe_low_largest_mid_stream)
            largest_heap = ota::stream_largest_block_reserve_bytes - 1;
        else
            free_heap = ota::stream_heap_reserve_bytes - 1;
    }
    return static_cast<int>(n);
}
void close_input(void* context) {
    assert(context == &image_open && image_open);
    image_open   = false;
    free_heap    = probe_post_close_free;
    largest_heap = probe_post_close_largest;
    ++closes;
}
} // namespace

size_t heap_caps_get_free_size(unsigned caps) {
    assert(caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return free_heap;
}
size_t heap_caps_get_largest_free_block(unsigned caps) {
    assert(caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return largest_heap;
}
int64_t esp_timer_get_time() { return clock_us; }
size_t  httpd_req_get_hdr_value_len(httpd_req_t*, const char* key) {
    const auto found = headers.find(key);
    return found == headers.end() ? 0 : found->second.size();
}
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t*, const char* key, char* dest, size_t length) {
    const auto found = headers.find(key);
    if (found == headers.end() || found->second.size() >= length) return ESP_FAIL;
    std::memcpy(dest, found->second.c_str(), found->second.size() + 1);
    return ESP_OK;
}
esp_err_t httpd_resp_set_status(httpd_req_t*, const char* status_line) {
    saw_connection_close = false;
    http_status          = std::stoi(status_line);
    return ESP_OK;
}
esp_err_t httpd_resp_set_type(httpd_req_t*, const char* type) {
    assert(std::strcmp(type, "application/json") == 0);
    return ESP_OK;
}
esp_err_t httpd_resp_set_hdr(httpd_req_t*, const char* key, const char* value) {
    if (std::strcmp(key, "Connection") == 0) {
        assert(std::strcmp(value, "close") == 0);
        saw_connection_close = true;
        return ESP_OK;
    }
    assert(std::strcmp(key, "Cache-Control") == 0 && std::strcmp(value, "no-store") == 0);
    return ESP_OK;
}
esp_err_t httpd_resp_send(httpd_req_t*, const char* value, ssize_t length) {
    assert(length == HTTPD_RESP_USE_STRLEN);
    response = value;
    return ESP_OK;
}
BaseType_t xTaskCreate(TaskFunction_t work, const char* name, uint32_t stack, void* context,
                       UBaseType_t priority, TaskHandle_t* handle) {
    assert(!pending_worker && !pending_context);
    assert(std::strcmp(name, "release_ota") == 0 && stack > 0 && priority > 0 && handle == nullptr);
    ++creates;
    if (fail_creation) return pdFALSE;
    pending_worker  = work;
    pending_context = context;
    return pdPASS;
}
void vTaskDelete(TaskHandle_t task) { assert(task == nullptr); }
void vTaskDelay(TickType_t delay) {
    assert(delay == pdMS_TO_TICKS(20));
    ++delay_calls;
    if (release_management_after_delays && delay_calls >= release_management_after_delays) {
        release_management_after_delays = 0;
        management                      = false;
    }
}

namespace supramatic::ota {
bool busy() { return ota_busy; }
bool transfer_active() noexcept { return quiesce_depth > 0; }
void begin_transfer_quiesce() noexcept { ++quiesce_depth; }
void end_transfer_quiesce() noexcept {
    assert(quiesce_depth > 0);
    --quiesce_depth;
}
bool try_management() {
    if (management || ota_busy || stable_inhibited) return false;
    management = true;
    return true;
}
void end_management() {
    assert(management);
    management = false;
}
const char* begin_stable_inhibit() {
    for (unsigned attempt = 0; management && !ota_busy; ++attempt) {
        if (attempt >= 25) return "busy";
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (ota_busy || management) return "busy";
    if (inhibit_blocked) return "update_blocked";
    ota_busy         = true;
    stable_inhibited = true;
    return nullptr;
}
void end_stable_inhibit() {
    assert(stable_inhibited && ota_busy);
    stable_inhibited = false;
    ota_busy         = false;
}
bool install_stable(StableInput input, const StableImage& image, uint32_t received_nonce,
                    const char* token, Authorized authorize, bool inhibit_held) {
    assert(inhibit_held && stable_inhibited && ota::busy() && ota::transfer_active());
    assert(input.context == &image_open && image_open);
    assert(input.read == read_input && input.close == close_input);
    assert(received_nonce == nonce && authorize(token));
    ++writer_calls;
    assert(image.size == 8192 && std::strcmp(image.version, "0.7.59") == 0);
    assert(image.sha256.front() == 0x22 && image.elf.front() == 0x33);
    input.close(input.context);
    stable_inhibited = false;
    ota_busy         = false;
    if (reject_install) return false;
    ++writes;
    return true;
}
bool stream_probe_health() {
    assert(stable_inhibited && ota::busy() && ota::transfer_active());
    ++probe_health_calls;
    return probe_health_ok;
}
} // namespace supramatic::ota

namespace supramatic::ota::release_source {
const char* fetch_offer(Offer& result, bool& newer) {
    assert(management);
    ++fetches;
    if (check_error) {
        newer = false;
        return check_error;
    }
    newer             = true;
    result.image.size = 8192;
    std::strcpy(result.image.version, "0.7.59");
    result.image.sha256.fill(0x22);
    result.image.elf.fill(0x33);
    result.manifest_sha.fill(0x11);
    return nullptr;
}
const char* open_image(const Offer& current, StableInput& source) {
    assert(ota::transfer_active() && ota::busy() && stable_inhibited && !management &&
           !image_open && current.manifest_sha.front() == 0x11);
    if (incompatible_image) return "update_blocked";
    ++opens;
    image_open = true;
    if (empty_heap_after_open || stream_floor_after_open || stream_low_largest_after_open) {
        free_heap    = (stream_floor_after_open || stream_low_largest_after_open)
                           ? ota::stream_heap_reserve_bytes
                           : ota::stream_heap_reserve_bytes - 1;
        largest_heap = stream_low_largest_after_open ? ota::stream_largest_block_reserve_bytes - 1
                                                     : ota::stream_largest_block_reserve_bytes;
    }
    source = {&image_open, read_input, close_input};
    return nullptr;
}
const char* open_archive_probe(Offer& result, StableInput& source) {
    assert(ota::transfer_active() && ota::busy() && stable_inhibited && !management && !image_open);
    if (probe_open_error) return probe_open_error;
    ++opens;
    image_open         = true;
    probe_bytes_served = 0;
    result.image.size  = probe_image_size;
    std::strcpy(result.image.version, "0.7.78");
    result.image.sha256.fill(0x22);
    result.image.elf.fill(0x33);
    result.manifest_sha.fill(0x11);
    if (empty_heap_after_open || stream_floor_after_open || stream_low_largest_after_open) {
        free_heap    = (stream_floor_after_open || stream_low_largest_after_open)
                           ? ota::stream_heap_reserve_bytes
                           : ota::stream_heap_reserve_bytes - 1;
        largest_heap = stream_low_largest_after_open ? ota::stream_largest_block_reserve_bytes - 1
                                                     : ota::stream_largest_block_reserve_bytes;
    }
    source = {&image_open, read_probe_input, close_input};
    return nullptr;
}
} // namespace supramatic::ota::release_source

int main() {
    status("idle");
    assert(ota::release::check(&request, other_session, authorized) == ESP_FAIL);
    expect(403, "\"reason\":\"session_expired\"");
    assert(ota::release::install(&request, other_session, authorized) == ESP_FAIL);
    expect(403, "\"reason\":\"session_expired\"");
    request.content_len = 1;
    assert(ota::release::check(&request, session, authorized) == ESP_FAIL);
    expect(400, "invalid_release");
    request.content_len = 0;
    assert(creates == 0 && fetches == 0 && opens == 0);

    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    expect(202, "\"ok\":true");
    assert(ota::release::check(&request, session, authorized) == ESP_FAIL);
    expect(409, "busy");
    assert(creates == 1 && fetches == 0);
    permission = false;
    run_worker();
    status("error");
    expect(200, "session_expired");
    assert(fetches == 0);
    permission = true;

    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    largest_heap = ota::largest_block_reserve_bytes - 1;
    run_worker();
    status("error");
    expect(200, "insufficient_memory");
    expect_memory_log("check_before_fetch", available_heap, largest_heap);
    assert(fetches == 0 && !management);
    largest_heap = available_heap;
    check_available();
    install_headers();
    const auto checked     = creates;
    headers["X-OTA-Offer"] = image_sha;
    assert(ota::release::install(&request, session, authorized) == ESP_FAIL);
    expect(409, "invalid_release");
    install_headers();
    headers["X-ULP-Nonce"] = "00000000";
    assert(ota::release::install(&request, session, authorized) == ESP_FAIL);
    expect(409, "invalid_release");
    install_headers();
    headers.erase("X-Confirm-OTA");
    assert(ota::release::install(&request, session, authorized) == ESP_FAIL);
    expect(409, "invalid_release");
    install_headers();
    clock_us = 120000000;
    status("idle");
    assert(ota::release::install(&request, session, authorized) == ESP_FAIL);
    expect(409, "\"ok\":false");
    assert(creates == checked && opens == 0 && writes == 0);

    check_available();
    ota_busy = true;
    assert(ota::release::install(&request, session, authorized) == ESP_FAIL);
    expect(409, "busy");
    ota_busy  = false;
    free_heap = largest_heap = 0;
    assert(ota::release::install(&request, session, authorized) == ESP_FAIL);
    expect(503, "insufficient_memory");
    expect_memory_log("install_enqueue", 0, 0);
    assert(opens == 0 && creates == checked + 1);
    free_heap = largest_heap = available_heap;

    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    expect(202, "\"ok\":true");
    permission = false;
    run_worker();
    status("error", nonce);
    expect(200, "session_expired");
    assert(opens == 0 && closes == 0 && writer_calls == 0);
    permission = true;

    check_available();
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    management  = true;
    delay_calls = 0;
    run_worker();
    status("error", nonce);
    expect(200, "busy");
    assert(opens == 0 && closes == 0 && writer_calls == 0 && management && delay_calls == 25);
    management = false;

    check_available();
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    largest_heap = ota::largest_block_reserve_bytes - 1;
    run_worker();
    status("error", nonce);
    expect(200, "insufficient_memory");
    expect_memory_log("install_before_open", available_heap, largest_heap);
    assert(opens == 0 && closes == 0 && writer_calls == 0 && !management);
    largest_heap = available_heap;

    check_available();
    incompatible_image = true;
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    run_worker();
    status("error", nonce);
    expect(200, "update_blocked");
    assert(opens == 0 && closes == 0 && writer_calls == 0);
    incompatible_image = false;

    check_error = "ulp_migration_required";
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    expect(202, "\"ok\":true");
    status("checking");
    run_worker();
    status("error");
    expect(200, "\"reason\":\"ulp_migration_required\"");
    assert(opens == 0 && closes == 0 && writes == 0 && writer_calls == 0 && !management);
    check_error = nullptr;

    check_available();
    empty_heap_after_open = true;
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    expect(202, "\"ok\":true");
    run_worker();
    status("error", nonce);
    expect(200, "insufficient_memory");
    expect_memory_log("install_after_open", ota::stream_heap_reserve_bytes - 1,
                      ota::stream_largest_block_reserve_bytes);
    assert(opens == 1 && closes == 1 && !image_open && writes == 0 && writer_calls == 0);
    assert(free_heap == available_heap && largest_heap == available_heap);
    empty_heap_after_open = false;

    check_available();
    reject_install = true;
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    expect(202, "\"ok\":true");
    status("installing", nonce);
    const auto started = creates;
    assert(ota::release::install(&request, session, authorized) == ESP_FAIL);
    expect(409, "\"ok\":false");
    assert(ota::release::check(&request, session, authorized) == ESP_FAIL);
    expect(409, "\"ok\":false");
    assert(creates == started && opens == 1);
    run_worker();
    status("error", nonce);
    expect(200, "install_rejected");
    assert(opens == 2 && closes == 2 && !image_open && writes == 0);
    reject_install = false;

    check_available();
    fail_creation = true;
    assert(ota::release::install(&request, session, authorized) == ESP_FAIL);
    expect(503, "insufficient_memory");
    status("error", nonce);
    expect(200, "insufficient_memory");
    expect_memory_log("install_task", available_heap, available_heap);
    assert(opens == 2 && writes == 0);
    fail_creation = false;

    check_available();
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    expect(202, "\"ok\":true");
    run_worker();
    status("submitted", nonce);
    expect(200, "\"offer\":\"" + offer_id + "\"");
    expect(200, "\"sha256\":\"" + image_sha + "\"");
    assert(opens == 3 && closes == 3 && !image_open && writes == 1 && !management);

    // Transient management lock recovers cleanly within the bounded retry budget for check().
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    management                      = true;
    delay_calls                     = 0;
    release_management_after_delays = 3;
    const auto fetches_before       = fetches;
    run_worker();
    status("available");
    assert(!management && delay_calls == 3 && fetches == fetches_before + 1);

    // Transient management lock recovers cleanly within the bounded retry budget for install().
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    management                      = true;
    delay_calls                     = 0;
    release_management_after_delays = 4;
    run_worker();
    status("submitted", nonce);
    assert(opens == 4 && closes == 4 && !image_open && writes == 2 && !management &&
           delay_calls == 4);

    // If OTA becomes busy during management contention, retry stops immediately.
    check_available();
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    management  = true;
    ota_busy    = true;
    delay_calls = 0;
    run_worker();
    status("error", nonce);
    expect(200, "busy");
    assert(opens == 4 && closes == 4 && writes == 2 && delay_calls == 0 && management);
    ota_busy   = false;
    management = false;

    // Pre-open still enforces heap_reserve_bytes while open-stream install admits
    // stream_heap_reserve_bytes.
    check_available();
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    free_heap = ota::heap_reserve_bytes - 1;
    run_worker();
    status("error", nonce);
    expect(200, "insufficient_memory");
    expect_memory_log("install_before_open", ota::heap_reserve_bytes - 1, available_heap);
    free_heap = available_heap;

    check_available();
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    expect(202, "\"ok\":true");
    // Drop free heap and largest block to exact streaming floors only after open_image() runs.
    stream_floor_after_open = true;
    free_heap               = ota::heap_reserve_bytes;
    largest_heap            = ota::largest_block_reserve_bytes;
    run_worker();
    status("submitted", nonce);
    assert(writes == 3 && closes == 5 && !image_open && !management);
    stream_floor_after_open = false;
    free_heap               = available_heap;
    largest_heap            = available_heap;

    // A largest block just below stream_largest_block_reserve_bytes fails after open_image().
    check_available();
    stream_low_largest_after_open = true;
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    expect(202, "\"ok\":true");
    run_worker();
    status("error", nonce);
    expect(200, "insufficient_memory");
    expect_memory_log("install_after_open", ota::stream_heap_reserve_bytes,
                      ota::stream_largest_block_reserve_bytes - 1);
    assert(opens == 6 && closes == 6 && !image_open && writes == 3 && !management);
    stream_low_largest_after_open = false;
    free_heap                     = available_heap;
    largest_heap                  = available_heap;

    // Stream probe validates X-OTA-Stream-Probe header, reads 20 KiB under stream headroom,
    // closes TLS before post-close validation headroom checks, and never writes to flash.
    headers["X-OTA-Stream-Probe"] = "bad";
    assert(ota::release::check(&request, session, authorized) == ESP_FAIL);
    expect(400, "invalid_release");

    headers["X-OTA-Stream-Probe"] = "1";
    const auto opens_before_probe = opens;
    const auto closes_before      = closes;
    const auto writes_before      = writes;
    const auto writers_before     = writer_calls;
    probe_health_calls            = 0;
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    expect(202, "\"ok\":true");
    status("checking");
    run_worker();
    status("current");
    expect(200, "\"reason\":\"stream_probe_ok\"");
    assert(opens == opens_before_probe + 1 && closes == closes_before + 1 && !image_open);
    assert(writes == writes_before && writer_calls == writers_before && !management);
    assert(probe_bytes_served == 20480 && probe_health_calls == 2);

    // Open error closes cleanly and records reason.
    probe_open_error = "download_failed";
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    run_worker();
    status("error");
    expect(200, "\"reason\":\"download_failed\"");
    assert(!image_open && !management);
    probe_open_error = nullptr;

    // Low heap immediately after open fails with probe_after_open.
    empty_heap_after_open = true;
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    run_worker();
    status("error");
    expect(200, "\"reason\":\"insufficient_memory\"");
    expect_memory_log("probe_after_open", ota::stream_heap_reserve_bytes - 1,
                      ota::stream_largest_block_reserve_bytes);
    assert(!image_open && !management);
    empty_heap_after_open = false;
    free_heap = largest_heap = available_heap;

    // Mid-stream largest-block dip fails with probe_stream and closes TLS.
    probe_low_heap_after_bytes   = 4096;
    probe_low_largest_mid_stream = true;
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    run_worker();
    status("error");
    expect(200, "\"reason\":\"insufficient_memory\"");
    expect_memory_log("probe_stream", available_heap, ota::stream_largest_block_reserve_bytes - 1);
    assert(!image_open && !management);
    probe_low_heap_after_bytes   = 0;
    probe_low_largest_mid_stream = false;
    free_heap = largest_heap = available_heap;

    // stream_probe_health() failure fails with update_health and closes TLS.
    probe_health_ok = false;
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    run_worker();
    status("error");
    expect(200, "\"reason\":\"update_health\"");
    assert(!image_open && !management);
    probe_health_ok = true;

    // Post-close headroom failure fails with probe_after_close.
    probe_post_close_largest = ota::validation_largest_block_bytes - 1;
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    run_worker();
    status("error");
    expect(200, "\"reason\":\"insufficient_memory\"");
    expect_memory_log("probe_after_close", available_heap, ota::validation_largest_block_bytes - 1);
    assert(!image_open && !management);
    probe_post_close_free = probe_post_close_largest = available_heap;
    free_heap = largest_heap = available_heap;

    // Timeout during stream read aborts cleanly with download_failed.
    probe_timeout_left = 10;
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    run_worker();
    status("error");
    expect(200, "\"reason\":\"download_failed\"");
    assert(!image_open && !management);
    probe_timeout_left = 0;

    // Slow-trickle reads exceeding probe_timeout_us abort even without Read::timeout.
    probe_trickle_step_us = 10000000;
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    run_worker();
    status("error");
    expect(200, "\"reason\":\"download_failed\"");
    assert(!image_open && !management);
    probe_trickle_step_us = 0;

    // Refused bus inhibit (e.g., moving door) rejects both stream probe and install before open.
    inhibit_blocked          = true;
    const auto opens_blocked = opens;
    assert(ota::release::check(&request, session, authorized) == ESP_OK);
    run_worker();
    status("error");
    expect(200, "\"reason\":\"update_blocked\"");
    assert(opens == opens_blocked && !image_open && !management);
    headers.erase("X-OTA-Stream-Probe");

    check_available();
    assert(ota::release::install(&request, session, authorized) == ESP_OK);
    run_worker();
    status("error", nonce);
    expect(200, "\"reason\":\"update_blocked\"");
    assert(opens == opens_blocked && !image_open && !management);
    inhibit_blocked = false;

    std::puts("stable release runtime passed");
}
