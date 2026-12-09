// SPDX-License-Identifier: MIT
// Compile the whole production OTA adapter. SDK/signature/hash functions are failure adapters;
// actual RSA verification and flash/boot behavior require their separate SDK/bench evidence.
#define SUPRAMATIC_MONITOR_RUNTIME_TEST 1
#include "../main/ota.cpp"
#ifdef SUPRAMATIC_HCP_ULP
#include "../main/ulp_update_guard.cpp"
#endif
#include <cassert>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>
using namespace supramatic;
namespace {
bool     supervision_ok = true;
unsigned owner_beats{};
} // namespace
namespace supramatic::monitoring {
bool probation_ready() { return supervision_ok; }
void beat(Service service, bool) {
    if (service == Service::Owner) ++owner_beats;
}
} // namespace supramatic::monitoring
#ifdef SUPRAMATIC_HCP_ULP
extern "C" {
supramatic::ulp::CpuRetention          hcp_ulp_retained{};
supramatic::ulp::flash::Receipt        hcp_ulp_flash_receipt{};
supramatic::ulp::continuation::Receipt hcp_ulp_update_receipt{};
supramatic::ulp::OtaWatermarks         hcp_ulp_ota_watermarks{};
}
esp_reset_reason_t esp_reset_reason() { return ESP_RST_SW; }
#endif
#ifdef SUPRAMATIC_HCP_ULP
namespace supramatic::flash_probe {
bool     used{}, active{};
unsigned queued{}, outcome{};
void     initialize(const uint8_t* root) {
    used = active = false;
    queued = outcome = 0;
    auto& f          = hcp_ulp_flash_receipt;
    if (!root || !ulp::flash::valid(f) || f.state != ulp::flash::Passed ||
        std::memcmp(f.elf, root, 32))
        ulp::flash::recover(f, false, esp_app_get_description()->app_elf_sha256);
    used = f.state != ulp::flash::Idle;
}
void evidence(ulp::flash::Receipt& out) { out = hcp_ulp_flash_receipt; }
bool available() { return !used; }
bool faulted() { return hcp_ulp_flash_receipt.state == ulp::flash::Failed; }
bool retire_passed() {
    auto& f = hcp_ulp_flash_receipt;
    if (active || !ulp::flash::valid(f) || f.state != ulp::flash::Passed || !f.restored)
        return false;
    f    = {};
    used = false;
    return true;
}
bool busy() { return active; }
bool queue(uint32_t nonce, uint32_t, bool recover) {
    if (!nonce || (used && !(recover && ulp::flash::recoverable(hcp_ulp_flash_receipt))))
        return false;
    used = active = true;
    ++queued;
    return true;
}
unsigned poll() {
    const auto r = outcome;
    if (r) active = false;
    if (r == 2) hcp_ulp_flash_receipt.state = ulp::flash::Failed;
    outcome = 0;
    return r;
}
int status_json(char* out, size_t cap) { return std::snprintf(out, cap, "{}"); }
} // namespace supramatic::flash_probe
#endif
namespace {
struct Restart {};
uint64_t micro_offset{};
uint64_t receive_delay_ms{};
uint64_t clock_ms      = 1000;
bool     authorization = true, bus_during{}, timeout_during{}, lose_at_end{}, write_fail{},
     begin_fail{}, end_fail{}, boot_fail{}, confirm_fail{}, timer_fail{}, check_lock{};
bool     pause_ok = true, pause_held{}, lose_pause_during{}, lose_pause_end{};
unsigned pause_requests{}, boot_restores{};
bool     status_stalled{}, bus_silent{}, door_inhibited{};
#ifdef SUPRAMATIC_HCP_ULP
bool disconnected_during_upload{}, ota_abort_fails{};
#endif
#ifdef SUPRAMATIC_STABLE_OTA
const unsigned* expected_stable_close{};
#endif
unsigned begins{}, writes{}, ends{}, aborts{}, selections{}, confirmations{}, rollbacks{},
    restarts{}, stops{}, deletes{}, boot_partition_reads{}, partition_state_reads{};
unsigned               delay_calls{}, release_management_after_delays{};
std::function<void()>  on_delay;
uint64_t               log_baseline{};
size_t                 fake_free_internal = 128000, fake_largest_internal = 64000;
size_t                 fake_recovered_free = 128000, fake_recovered_largest = 64000;
unsigned               heap_query_count{}, fake_dip_at_query{}, fake_heap_recover_at_query{};
esp_ota_img_states_t   boot_state = ESP_OTA_IMG_VALID, inactive_state = ESP_OTA_IMG_NEW;
bool                   inactive_state_override{}, custom_inactive_desc{};
esp_err_t              inactive_state_err = ESP_OK, inactive_desc_err = ESP_OK;
esp_app_desc_t         inactive_desc{};
esp_partition_t        part0{0x380000, 0x80000, "ota_0"}, part1{0x380000, 0x400000, "ota_1"};
const esp_partition_t* running = &part0;
const esp_partition_t* selected_boot{};
bool                   select_then_error{}, invalidate_fails{}, reset_after_confirmation{};
esp_app_desc_t         description{};
GarageObservation      observation;
unsigned               observation_reads{}, flip_status_after_read{};
uint64_t               flip_status_value_us{};
std::vector<uint8_t>   body, written;
size_t                 position{};
std::map<std::string, std::string> headers;
std::string                        response;
int                                http_status{};
void (*deadline_callback)(void*);
} // namespace
int64_t esp_timer_get_time() { return static_cast<int64_t>(clock_ms * 1000 + micro_offset); }
const esp_app_desc_t* esp_app_get_description() { return &description; }
GarageObservation     supramatic::read_hcp_observation() {
    ++observation_reads;
    const auto snapshot = observation;
    if (flip_status_after_read && observation_reads == flip_status_after_read) {
        observation.transport.ulp.last_status_us = flip_status_value_us;
        flip_status_after_read                   = 0;
    }
    return snapshot;
}
bool barrier_ok = true, barrier_held{};
bool supramatic::acquire_update_inhibit() {
    barrier_held = barrier_ok;
#ifdef SUPRAMATIC_HCP_ULP
    observation.transport.ulp.inhibited = barrier_ok;
#endif
    return barrier_ok;
}
bool supramatic::update_inhibit_acknowledged() { return barrier_held; }
bool supramatic::acquire_hcp_pause(hcp::PauseReport* result) {
    assert(barrier_held && begins == 0);
    ++pause_requests;
    pause_held                                   = pause_ok;
    observation.transport.pause.active           = true;
    observation.transport.pause.announced        = true;
    observation.transport.pause.confirmed        = pause_ok;
    observation.transport.pause.named_address    = pause_ok ? 2 : 0;
    observation.transport.pause.acknowledgements = pause_ok ? 1 : 0;
    observation.transport.pause.timed_out        = !pause_ok;
    if (result) *result = observation.transport.pause;
    return pause_ok;
}
bool supramatic::hcp_pause_valid() { return pause_held; }
void supramatic::release_update_inhibit() {
    barrier_held = false;
    pause_held   = false;
#ifdef SUPRAMATIC_HCP_ULP
    observation.transport.ulp.inhibited = false;
#endif
}
void supramatic::inhibit_door_commands() { door_inhibited = true; }
namespace supramatic::diagnostics {
void record(uint64_t, const char*, size_t) {}
} // namespace supramatic::diagnostics
// Override the diagnostics inline printer's narrow dependency.
namespace supramatic::diagnostics {
void capture(std::string_view) {}
} // namespace supramatic::diagnostics
const esp_partition_t* esp_ota_get_running_partition() { return running; }
const esp_partition_t* esp_ota_get_next_update_partition(const esp_partition_t*) {
    return running == &part0 ? &part1 : &part0;
}
const esp_partition_t* esp_ota_get_boot_partition() {
    ++boot_partition_reads;
    return selected_boot ? selected_boot : running;
}
esp_err_t esp_ota_get_state_partition(const esp_partition_t* slot, esp_ota_img_states_t* out) {
    ++partition_state_reads;
    if (slot != running) {
        *out = inactive_state;
        if (inactive_state_override) return inactive_state_err;
        return selected_boot == slot ? ESP_OK : ESP_FAIL;
    }
    *out = boot_state;
    return ESP_OK;
}
esp_err_t esp_ota_begin(const esp_partition_t* p, size_t n, esp_ota_handle_t* handle) {
    ++begins;
    assert(p != running && n == OTA_WITH_SEQUENTIAL_WRITES && barrier_held &&
           ota::update_guard_held());
    *handle = 7;
    return begin_fail ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_ota_write(esp_ota_handle_t handle, const void* data, size_t n) {
    assert(handle == 7);
    assert(ota::update_guard_held());
    assert(ota::transfer_active());
    ++writes;
    if (check_lock) assert(!ota::try_management());
    if (write_fail) return ESP_FAIL;
    const auto* p = static_cast<const uint8_t*>(data);
    written.insert(written.end(), p, p + n);
    return ESP_OK;
}
esp_err_t esp_ota_end(esp_ota_handle_t handle) {
    assert(handle == 7);
    ++ends;
#ifdef SUPRAMATIC_STABLE_OTA
    if (expected_stable_close) assert(*expected_stable_close == 1);
#endif
    if (lose_at_end) authorization = false;
    if (lose_pause_end) pause_held = false;
#ifdef SUPRAMATIC_HCP_ULP
    if (lose_pause_end) ++observation.transport.ulp.cookie;
#endif
    return end_fail ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_ota_abort(esp_ota_handle_t handle) {
    assert(handle == 7);
    ++aborts;
#ifdef SUPRAMATIC_HCP_ULP
    if (ota_abort_fails) return ESP_FAIL;
#endif
    return ESP_OK;
}
esp_err_t esp_ota_set_boot_partition(const esp_partition_t* p) {
    if (p == running) {
        ++boot_restores;
        return boot_fail ? ESP_FAIL : ESP_OK;
    }
    assert(ota::transfer_active());
    ++selections;
    if (boot_fail) return ESP_FAIL;
    selected_boot = p;
    return select_then_error ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_ota_get_partition_description(const esp_partition_t* slot, esp_app_desc_t* out) {
    if (slot != running && custom_inactive_desc) {
        *out = inactive_desc;
        return inactive_desc_err;
    }
    std::memcpy(out->app_elf_sha256, body.data() + 0xb0, 32);
    return ESP_OK;
}
esp_err_t esp_ota_mark_app_invalid_rollback() {
    if (invalidate_fails || !selected_boot || selected_boot == running) return ESP_FAIL;
    selected_boot = running;
    ++boot_restores;
    return ESP_OK;
}
esp_err_t esp_ota_mark_app_valid_cancel_rollback() {
    ++confirmations;
    if (confirm_fail) return ESP_FAIL;
    boot_state = ESP_OTA_IMG_VALID;
    if (reset_after_confirmation) throw Restart{};
    return ESP_OK;
}
esp_err_t esp_ota_mark_app_invalid_rollback_and_reboot() {
    ++rollbacks;
    throw Restart{};
}
void esp_restart() {
    ++restarts;
    throw Restart{};
}
esp_err_t esp_timer_create(const esp_timer_create_args_t* a, esp_timer_handle_t* out) {
    if (timer_fail) return ESP_FAIL;
    deadline_callback = a->callback;
    *out              = reinterpret_cast<void*>(1);
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t, uint64_t n) {
    assert(n == 70000000);
    return ESP_OK;
}
esp_err_t esp_timer_stop(esp_timer_handle_t) {
    ++stops;
    return ESP_OK;
}
esp_err_t esp_timer_delete(esp_timer_handle_t) {
    ++deletes;
    return ESP_OK;
}
#ifdef SUPRAMATIC_HCP_ULP
void refresh_ulp() {
    if (!observation.transport.ulp.enabled) return;
    observation.published_us = clock_ms * 1000;
    if (bus_silent) return;
    observation.garage.last_bus_us       = observation.garage.last_state_us =
        observation.garage.last_error_us = clock_ms * 1000;
    if (status_stalled) return;
    observation.transport.ulp.last_status_us = clock_ms * 1000;
    ++observation.counters.status_polls;
    ++observation.transport.replies;
}
#else
void refresh_ulp() {}
#endif
void vTaskDelay(TickType_t delay) {
    ++delay_calls;
    if (release_management_after_delays && delay_calls >= release_management_after_delays) {
        release_management_after_delays = 0;
        ota::end_management();
    }
    clock_ms += delay;
    if (on_delay) on_delay();
    refresh_ulp();
}
size_t heap_caps_get_free_size(unsigned) {
    ++heap_query_count;
    if (fake_heap_recover_at_query && heap_query_count >= fake_heap_recover_at_query)
        return fake_recovered_free;
    if (fake_dip_at_query && heap_query_count >= fake_dip_at_query) return 20000;
    return fake_free_internal;
}
size_t heap_caps_get_largest_free_block(unsigned) {
    if (fake_heap_recover_at_query && heap_query_count >= fake_heap_recover_at_query)
        return fake_recovered_largest;
    if (fake_dip_at_query && heap_query_count >= fake_dip_at_query) return 8192;
    return fake_largest_internal;
}
size_t    httpd_req_get_hdr_value_len(httpd_req_t*, const char* key) { return headers[key].size(); }
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t*, const char* key, char* out, size_t n) {
    auto it = headers.find(key);
    if (it == headers.end() || it->second.size() >= n) return ESP_FAIL;
    std::memcpy(out, it->second.c_str(), it->second.size() + 1);
    return ESP_OK;
}
esp_err_t httpd_resp_set_status(httpd_req_t*, const char* s) {
    http_status = std::stoi(s);
    return ESP_OK;
}
esp_err_t httpd_resp_set_type(httpd_req_t*, const char*) { return ESP_OK; }
esp_err_t httpd_resp_set_hdr(httpd_req_t*, const char*, const char*) { return ESP_OK; }
esp_err_t httpd_resp_send(httpd_req_t*, const char* data, ssize_t n) {
    response.assign(data, n < 0 ? std::strlen(data) : static_cast<size_t>(n));
    return ESP_OK;
}
int httpd_req_recv(httpd_req_t*, char* out, size_t bytes) {
#ifdef SUPRAMATIC_HCP_ULP
    if (disconnected_during_upload && position >= ota::app_prefix_bytes + 1024) return 0;
#endif
    if (position >= ota::app_prefix_bytes) {
        if (lose_pause_during) pause_held = false;
#ifdef SUPRAMATIC_HCP_ULP
        if (lose_pause_during) ++observation.transport.ulp.rx_timing_errors;
#endif
        if (timeout_during) {
            clock_ms += 10000;
            return HTTPD_SOCK_ERR_TIMEOUT;
        }
        if (bus_during) observation.garage.bus_seen = true;
    }
    if (position == body.size()) return 0;
    clock_ms += receive_delay_ms;
    refresh_ulp();
    auto count = std::min({bytes, size_t(127), body.size() - position});
    std::memcpy(out, body.data() + position, count);
    position += count;
    return static_cast<int>(count);
}
namespace {
bool authorized(const char* token) {
    return authorization && std::string(token) == std::string(32, 'a');
}
void reset(bool preserve_ticket = false) {
#ifdef SUPRAMATIC_HCP_ULP
    ota::ulp_restart_at.store(0);
    ota::previous_restart      = {};
    disconnected_during_upload = ota_abort_fails = false;
    if (!preserve_ticket) hcp_ulp_retained.restart = {};
    if (!preserve_ticket) {
        hcp_ulp_update_receipt = {};
        hcp_ulp_flash_receipt  = {};
        hcp_ulp_ota_watermarks = {};
    }
#endif
    pause_ok   = true;
    pause_held = lose_pause_during = lose_pause_end = false;
    pause_requests = boot_restores = 0;
    barrier_ok                     = true;
    barrier_held                   = false;
    ota::protocol_watch            = {};
    if (!preserve_ticket) {
        ota::retained_bus     = {};
        ota::ticket           = {};
        ota::retained_attempt = {};
    }
    ota::current_attempt  = {};
    ota::previous_attempt = {};
    ota::next_health_log  = 0;
    ota::phase.store(ota::Phase::Idle);
    ota::activity.store(0);
    ota::pending.store(false);
    ota::boot_ok.store(false);
    ota::reboot_at.store(0);
    ota::staged_partition = nullptr;
    status_stalled = bus_silent = door_inhibited = false;
    ota::received.store(0);
    ota::total.store(0);
    ota::probation   = {};
    ota::guard_timer = nullptr;
    supervision_ok   = true;
    authorization    = true;
    bus_during = timeout_during = lose_at_end = write_fail = begin_fail = end_fail = boot_fail =
        confirm_fail = timer_fail = check_lock = false;
    begins = writes = ends = aborts = selections = confirmations = rollbacks = restarts = stops =
        deletes = boot_partition_reads = partition_state_reads = 0;
    delay_calls = release_management_after_delays = 0;
    on_delay                                      = {};
    supramatic::diagnostics::LogWindow log_window{};
    log_baseline       = supramatic::diagnostics::ram_log.window(log_window) ? log_window.last : 0;
    fake_free_internal = fake_recovered_free = 128000;
    fake_largest_internal = fake_recovered_largest = 64000;
    heap_query_count = fake_dip_at_query = fake_heap_recover_at_query = 0;
    ota::transfer_quiesce_depth.store(0);
    position = 0;
    written.clear();
    response.clear();
    http_status       = 0;
    clock_ms          = 1000;
    micro_offset      = 0;
    receive_delay_ms  = 0;
    running           = &part0;
    selected_boot     = nullptr;
    select_then_error = invalidate_fails = reset_after_confirmation = false;
    boot_state                                                      = ESP_OTA_IMG_VALID;
    inactive_state                                                  = ESP_OTA_IMG_NEW;
    inactive_state_override = custom_inactive_desc = false;
    inactive_state_err = inactive_desc_err = ESP_OK;
    inactive_desc                          = {};
    std::memcpy(description.version, "0.2.20-dev", 11);
    std::memset(description.app_elf_sha256, 0x11, 32);
    observation                  = {};
    observation_reads            = 0;
    flip_status_after_read       = 0;
    flip_status_value_us         = 0;
    observation.responder_ready  = true;
    observation.published_us     = clock_ms * 1000;
    observation.stack_free_bytes = 1800;
    ota::publish_health({clock_ms, true, true, false, false, 180000, 131072, 8000});
    headers = {{"X-Confirm-OTA", "UPDATE"},
               {"X-OTA-Bench", "disconnected"},
               {"Content-Type", "application/octet-stream"}};
    body.assign(8192, 0);
    body[0]  = 0xe9;
    body[12] = 9;
    body[32] = 0x32;
    body[33] = 0x54;
    body[34] = 0xcd;
    body[35] = 0xab;
    std::memcpy(body.data() + 0x30, "0.2.21-dev", 11);
    std::memcpy(body.data() + 0x50, "supramatic-hcp-esp32", 20);
    ota::Descriptor id{};
    std::memcpy(body.data() + 288, &id, sizeof(id));
    std::memset(body.data() + 0xb0, 0x11, 32);
#ifdef SUPRAMATIC_HCP_ULP
    std::memset(body.data() + 0xb0, 0x22, 32);
#endif
    if (!preserve_ticket) ota::initialize();
}
void stable_candidate() {
    std::memcpy(body.data() + 0x30, "0.2.21", sizeof("0.2.21"));
    ota::Descriptor identity{};
    const char      stable_channel[sizeof(identity.identity.channel)] = "stable";
    std::memcpy(identity.identity.channel, stable_channel, sizeof(stable_channel));
    std::memcpy(body.data() + 288, &identity, sizeof(identity));
}
#ifdef SUPRAMATIC_STABLE_OTA
struct StableSource {
    unsigned              reads{}, closes{};
    bool                  inhibited_on_close{};
    int                   first_result{127};
    int                   stream_result{127};
    std::function<void()> on_first_read;
    std::function<void()> on_close;
    ota::StableInput      input() { return {this, read, close}; }
    static int            read(void* context, uint8_t* out, size_t size) {
        auto& source = *static_cast<StableSource*>(context);
        assert(source.closes == 0);
        const auto result = ++source.reads == 1 ? source.first_result : source.stream_result;
        if (source.reads == 1 && source.on_first_read) source.on_first_read();
        if (result <= 0) return result;
        return httpd_req_recv(nullptr, reinterpret_cast<char*>(out), size);
    }
    static void close(void* context) {
        auto& source = *static_cast<StableSource*>(context);
        ++source.closes;
        source.inhibited_on_close = barrier_held;
        if (source.on_close) source.on_close();
    }
};
ota::StableImage signed_offer() {
    ota::StableImage offer{};
    offer.size = body.size();
    std::memcpy(offer.version, body.data() + 0x30, sizeof(offer.version));
    std::memcpy(offer.elf.data(), body.data() + 0xb0, offer.elf.size());
    mbedtls_sha256_context hash;
    mbedtls_sha256_init(&hash);
    assert(mbedtls_sha256_starts(&hash, 0) == 0);
    assert(mbedtls_sha256_update(&hash, body.data(), body.size()) == 0);
    assert(mbedtls_sha256_finish(&hash, offer.sha256.data()) == 0);
    mbedtls_sha256_free(&hash);
    return offer;
}
#endif
int upload() {
    httpd_req_t request{};
    request.content_len = body.size();
    return ota::upload(&request, std::string(32, 'a').c_str(), authorized);
}
void healthy_tick(uint64_t at) {
    clock_ms                 = at;
    observation.published_us = clock_ms * 1000;
    refresh_ulp();
    ota::publish_health({clock_ms, true, true, false, false, 180000, 131072, 8000});
    ota::poll();
}
} // namespace
int main() {
#ifdef SUPRAMATIC_HCP_ULP
    reset();
    boot_state = ESP_OTA_IMG_ABORTED;
    ota::initialize();
    assert(ota::phase.load() == ota::Phase::Fault && door_inhibited);
    for (unsigned scenario = 0; scenario < 12; ++scenario) {
        reset();
        observation.garage.bus_seen = observation.garage.state_valid = true;
        observation.garage.actuator_error_valid                      = true;
        observation.garage.state                                     = DoorState::Closed;
        observation.garage.last_bus_us           = observation.garage.last_state_us =
            observation.garage.last_error_us     = clock_ms * 1000;
        observation.counters.status_polls        = 1;
        observation.transport.ulp                = {true, true, 7, 1, 322};
        observation.transport.ulp.control_epoch  = 1;
        observation.transport.ulp.last_status_us = clock_ms * 1000;
        headers["X-Confirm-ULP-Restart"]         = "RESTART";
        headers["X-ULP-Mode"]                    = "development";
        headers["X-ULP-Nonce"]                   = "12345678";
        httpd_req_t request{};
        if (scenario == 1) authorization = false;
        if (scenario == 2) headers.erase("X-Confirm-ULP-Restart");
        if (scenario == 3) headers["X-ULP-Nonce"] = "0000000z";
        if (scenario == 4) request.content_len = 1;
        if (scenario == 5) observation.garage.state = DoorState::Closing;
        if (scenario == 6) barrier_ok = false;
        if (scenario == 7) observation.transport.parity_errors = 1;
        if (scenario == 8) observation.published_us = 1;
        if (scenario >= 10) {
            observation.counters.crc_errors = 1;
            ulp_update::observe_crc();
            clock_ms += 10000;
            ++observation.counters.status_polls;
            refresh_ulp();
        }
        ota::probe_ulp_restart(&request, std::string(32, 'a').c_str(), authorized);
        assert(http_status == (scenario == 0 || scenario >= 9 ? 202
                               : scenario == 1                ? 403
                               : scenario < 5                 ? 400
                                                              : 409));
        assert(begins == 0 && writes == 0 && selections == 0 && restarts == 0);
        if (scenario != 0 && scenario < 9) {
            assert(!ota::busy() && !barrier_held);
            continue;
        }
        assert(!ota::try_management() && barrier_held);
        assert(ulp::restart_valid(hcp_ulp_retained.restart, description.app_elf_sha256));
#ifdef SUPRAMATIC_STABLE_OTA
        const std::string replacement_session(32, 'b');
        ota::send_ulp_restart_status(&request, replacement_session.c_str());
        assert(response.find(replacement_session) == std::string::npos);
#endif
        clock_ms += 1000;
        refresh_ulp();
        if (scenario == 9 || scenario == 11) {
            if (scenario == 9) ++observation.transport.ulp.rx_timing_errors;
            if (scenario == 11) ++observation.counters.crc_errors;
            ota::poll();
            assert(restarts == 0 && !ota::busy() && !barrier_held);
            assert(hcp_ulp_retained.restart.magic == 0);
        } else {
            try {
                ota::poll();
                assert(false);
            } catch (const Restart&) {}
            assert(restarts == 1);
            ota::ulp_restart_at.store(0); // main BSS is reinitialized by software reset
            ota::activity.store(0);
            ota::initialize();
#ifdef SUPRAMATIC_STABLE_OTA
            ota::send_ulp_restart_status(&request, replacement_session.c_str());
            assert(response.find("\"restarted_session\":\"" + replacement_session + "\"") !=
                   std::string::npos);
#else
            ota::send_ulp_restart_status(&request);
#endif
            assert(response.find("\"software_reset_observed\":true") != std::string::npos);
            assert(response.find("\"nonce\":305419896") != std::string::npos);
            assert(response.find("\"ota_enabled\":false") != std::string::npos);
        }
    }
    std::puts("ULP product restart: auth, explicit mode/nonce, moving/stale/fault refusals, "
              "positive drain, cancellation and ELF-bound receipt passed");
    {
        auto setup_restart_probe = [&] {
            reset();
            observation.garage.bus_seen = observation.garage.state_valid = true;
            observation.garage.actuator_error_valid                      = true;
            observation.garage.state                                     = DoorState::Closed;
            observation.garage.last_bus_us           = observation.garage.last_state_us =
                observation.garage.last_error_us     = clock_ms * 1000;
            observation.counters.status_polls        = 1;
            observation.transport.ulp                = {true, true, 7, 1, 322};
            observation.transport.ulp.control_epoch  = 1;
            observation.transport.ulp.last_status_us = clock_ms * 1000;
            headers["X-Confirm-ULP-Restart"]         = "RESTART";
            headers["X-ULP-Mode"]                    = "development";
            headers["X-ULP-Nonce"]                   = "12345678";
        };
        setup_restart_probe();
        assert(ota::try_management());
        httpd_req_t request{};
        ota::probe_ulp_restart(&request, std::string(32, 'a').c_str(), authorized);
        assert(http_status == 409 && delay_calls == 25 && ota::ulp_restart_at.load() == 0);
        ota::end_management();

        setup_restart_probe();
        assert(ota::try_management());
        release_management_after_delays = 3;
        ota::probe_ulp_restart(&request, std::string(32, 'a').c_str(), authorized);
        assert(http_status == 202 && release_management_after_delays == 0 &&
               ota::ulp_restart_at.load() != 0);
        ota::ulp_restart_at.store(0);
        ota::end_management();

        setup_restart_probe();
        ota::activity.store(3);
        ota::probe_ulp_restart(&request, std::string(32, 'a').c_str(), authorized);
        assert(http_status == 409 && delay_calls == 0 && ota::ulp_restart_at.load() == 0);
        ota::activity.store(0);
    }
    for (unsigned scenario = 0; scenario < 13; ++scenario) {
        reset();
        observation.garage.bus_seen = observation.garage.state_valid = true;
        observation.garage.actuator_error_valid                      = true;
        observation.garage.state                                     = DoorState::Closed;
        observation.garage.last_bus_us           = observation.garage.last_state_us =
            observation.garage.last_error_us     = clock_ms * 1000;
        observation.counters.status_polls        = 1;
        observation.transport.ulp                = {true, true, 7, 1, 322};
        observation.transport.ulp.control_epoch  = 1;
        observation.transport.ulp.last_status_us = clock_ms * 1000;
        ota::previous_restart                    = {0x55525031, 9, 7, {}, 0};
        std::memcpy(ota::previous_restart.elf, description.app_elf_sha256, 32);
        ota::previous_restart.check    = ulp::restart_check(ota::previous_restart);
        headers["X-Confirm-ULP-Flash"] = "FLASH";
        headers["X-ULP-Mode"]          = "development";
        headers["X-ULP-Nonce"]         = "10203040";
        httpd_req_t request{};
        if (scenario == 1) authorization = false;
        if (scenario == 2) headers.erase("X-Confirm-ULP-Flash");
        if (scenario == 3) headers["X-ULP-Nonce"] = "00000000";
        if (scenario == 4) request.content_len = 1;
        if (scenario == 5) ota::previous_restart = {};
        if (scenario == 6) observation.transport.ulp.cookie = 8;
        if (scenario == 7) observation.transport.parity_errors = 1;
        if (scenario == 8) observation.garage.state = DoorState::Opening;
        if (scenario == 9) barrier_ok = false;
        if (scenario == 10) observation.published_us = 1;
        if (scenario == 11) flash_probe::used = true;
        ota::probe_ulp_flash(&request, std::string(32, 'a').c_str(), authorized);
        assert(http_status == (scenario == 0 || scenario == 12 ? 202
                               : scenario == 1                 ? 403
                               : scenario < 5                  ? 400
                                                               : 409));
        assert(begins == 0 && writes == 0 && selections == 0 && restarts == 0);
        assert(flash_probe::queued == (scenario == 0 || scenario == 12 ? 1U : 0U));
        assert(barrier_held == (scenario == 0 || scenario == 12));
        if (scenario == 0 || scenario == 12) assert(ota::busy() && !ota::try_management());
        if (scenario == 0 || scenario == 12) {
            flash_probe::outcome = scenario == 0 ? 1 : 2;
            ota::poll();
            assert(!ota::busy() && !barrier_held);
            assert(ota::recovery_inhibits_motion() == (scenario == 12));
            assert(!flash_probe::available() && ota::try_management());
            ota::end_management();
        }
    }
    std::puts("ULP flash request: auth/mode/nonce/body, exact restart receipt, stale/moving/fault "
              "refusals, inhibit and single-use queue passed");
    {
        auto setup_flash_probe = [&] {
            reset();
            observation.garage.bus_seen = observation.garage.state_valid = true;
            observation.garage.actuator_error_valid                      = true;
            observation.garage.state                                     = DoorState::Closed;
            observation.garage.last_bus_us           = observation.garage.last_state_us =
                observation.garage.last_error_us     = clock_ms * 1000;
            observation.counters.status_polls        = 1;
            observation.transport.ulp                = {true, true, 7, 1, 322};
            observation.transport.ulp.control_epoch  = 1;
            observation.transport.ulp.last_status_us = clock_ms * 1000;
            ota::previous_restart                    = {0x55525031, 9, 7, {}, 0};
            std::memcpy(ota::previous_restart.elf, description.app_elf_sha256, 32);
            ota::previous_restart.check    = ulp::restart_check(ota::previous_restart);
            headers["X-Confirm-ULP-Flash"] = "FLASH";
            headers["X-ULP-Mode"]          = "development";
            headers["X-ULP-Nonce"]         = "10203040";
        };
        setup_flash_probe();
        assert(ota::try_management());
        httpd_req_t request{};
        ota::probe_ulp_flash(&request, std::string(32, 'a').c_str(), authorized);
        assert(http_status == 409 && delay_calls == 25 && flash_probe::queued == 0);
        ota::end_management();

        setup_flash_probe();
        assert(ota::try_management());
        release_management_after_delays = 3;
        ota::probe_ulp_flash(&request, std::string(32, 'a').c_str(), authorized);
        assert(http_status == 202 && release_management_after_delays == 0 &&
               flash_probe::queued == 1);
        flash_probe::outcome = 1;
        ota::poll();
        ota::end_management();

        setup_flash_probe();
        ota::activity.store(3);
        ota::probe_ulp_flash(&request, std::string(32, 'a').c_str(), authorized);
        assert(http_status == 409 && delay_calls == 0 && flash_probe::queued == 0);
        ota::activity.store(0);
    }
#include "ulp_ota_cases.hpp"
#else
    reset();
    assert(!ota::try_fault_recovery(observation) && !ota::fault_recovery_ready(observation));
    pause_ok = false;
    assert(upload() == ESP_FAIL && http_status == 409);
    assert(pause_requests == 1 && begins == 0 && writes == 0 && ends == 0 && selections == 0);
    assert(restarts == 0 && !barrier_held && !ota::busy());
    assert(response.find("flash not started") != std::string::npos);
    reset();
    lose_pause_during = true;
    assert(upload() == ESP_FAIL && aborts == 1 && selections == 0 && restarts == 0);
    assert(response.find("HCP pause") != std::string::npos);
    reset();
    lose_pause_end = true;
    assert(upload() == ESP_FAIL && ends == 1 && selections == 0 && restarts == 0);
    reset();
    assert(upload() == ESP_OK && selections == 0);
    pause_held = false;
    clock_ms += 1600;
    ota::poll();
    assert(restarts == 0 && boot_restores == 0 && selections == 0 && !ota::busy() && !barrier_held);
    reset();
    assert(upload() == ESP_OK);
    boot_fail = true;
    clock_ms += 1600;
    ota::poll();
    assert(restarts == 0 && boot_restores == 0 && selections == 1 && !ota::boot_ok.load() &&
           door_inhibited && ota::busy());
    // Probe admission never erases, writes, selects a boot slot or restarts.
    for (unsigned scenario = 0; scenario < 5; ++scenario) {
        reset();
        httpd_req_t probe{};
        headers["X-OTA-Mode"]          = "development";
        headers["X-Confirm-HCP-Pause"] = "PROBE";
        if (scenario == 1) pause_ok = false;
        if (scenario == 2) authorization = false;
        if (scenario == 3) headers.erase("X-Confirm-HCP-Pause");
        if (scenario == 4) probe.content_len = 1;
        ota::probe_hcp_pause(&probe, std::string(32, 'a').c_str(), authorized);
        assert(http_status == (scenario == 0   ? 200
                               : scenario == 1 ? 409
                               : scenario == 2 ? 403
                                               : 400));
        assert(begins == 0 && writes == 0 && selections == 0 && restarts == 0 && !ota::busy());
        assert(!barrier_held && !hcp_pause_valid());
        if (scenario == 0) {
            pause_ok = false;
            assert(upload() == ESP_FAIL && http_status == 409 && begins == 0);
            assert(pause_requests == 2); // A successful probe cannot authorize a subsequent upload.
        }
    }
    // Probe management contention retries transient owner activity=1 and rejects persistent or
    // active OTA.
    {
        reset();
        httpd_req_t probe{};
        headers["X-OTA-Mode"]          = "development";
        headers["X-Confirm-HCP-Pause"] = "PROBE";
        assert(ota::try_management());
        ota::probe_hcp_pause(&probe, std::string(32, 'a').c_str(), authorized);
        assert(http_status == 409 && delay_calls == 25 && pause_requests == 0);
        ota::end_management();

        reset();
        headers["X-OTA-Mode"]          = "development";
        headers["X-Confirm-HCP-Pause"] = "PROBE";
        assert(ota::try_management());
        release_management_after_delays = 3;
        ota::probe_hcp_pause(&probe, std::string(32, 'a').c_str(), authorized);
        assert(http_status == 200 && release_management_after_delays == 0 && pause_requests == 1);

        reset();
        headers["X-OTA-Mode"]          = "development";
        headers["X-Confirm-HCP-Pause"] = "PROBE";
        ota::activity.store(3);
        ota::probe_hcp_pause(&probe, std::string(32, 'a').c_str(), authorized);
        assert(http_status == 409 && delay_calls == 0 && pause_requests == 0);
        ota::activity.store(0);
    }
    reset();
    barrier_ok = false;
    assert(upload() == ESP_FAIL && http_status == 503 && begins == 0 && !barrier_held);
    reset();
    authorization = false;
    assert(upload() == ESP_FAIL && http_status == 403 && begins == 0);
    reset();
    headers.erase("X-Confirm-OTA");
    assert(upload() == ESP_FAIL && http_status == 400 && begins == 0);
    reset();
    headers.erase("X-OTA-Bench");
    assert(upload() == ESP_FAIL && http_status == 409 && begins == 0);
    reset();
    observation.garage.bus_seen = true;
    assert(upload() == ESP_FAIL && http_status == 409 && begins == 0);
    // Development browser clients can update with current and newly arriving HCP traffic.
    reset();
    headers.erase("X-OTA-Bench");
    headers["X-OTA-Mode"]       = "development";
    observation.garage.bus_seen = true;
    bus_during                  = true;
    assert(upload() == ESP_OK && http_status == 202 && selections == 0);
    assert(ota::ticket.magic == 0x534D4456);
    // A slow but progressing link may exceed the old two-minute cap. A stalled
    // body and an excessive total duration still abort before boot selection.
    reset();
    headers["X-OTA-Mode"] = "development";
    receive_delay_ms      = 2500;
    assert(upload() == ESP_OK && http_status == 202 && selections == 0);
    assert(clock_ms > 121000 && clock_ms < 301000 && written == body);
    reset();
    headers["X-OTA-Mode"] = "development";
    receive_delay_ms      = 5000;
    assert(upload() == ESP_FAIL && selections == 0 && aborts == 1);
    assert(response.find("Upload deadline exceeded") != std::string::npos);
    reset();
    headers["X-OTA-Mode"] = "development";
    timeout_during        = true;
    assert(upload() == ESP_FAIL && selections == 0 && aborts == 1);
    assert(response.find("Upload stalled") != std::string::npos);
    reset();
    headers["X-OTA-Mode"] = "development";
    assert(upload() == ESP_OK);
    reset(true);
    running                     = &part1;
    boot_state                  = ESP_OTA_IMG_PENDING_VERIFY;
    observation.garage.bus_seen = true;
    ota::initialize();
    assert(ota::approved_boot && !ota::legacy_bench_boot);
    supervision_ok = false;
    healthy_tick(1000);
    assert(confirmations == 0 && (ota::current_attempt.issues & ota::SupervisionReserve));
    supervision_ok = true;
    for (uint64_t t = 2000; t <= 32000; t += 250) healthy_tick(t);
    assert(confirmations == 1 && !ota::pending.load());
    assert(ota::report_valid(ota::retained_attempt) && ota::retained_attempt.stage == 2);
    // A previously live installation must not confirm a heartbeat-only HCP regression.
    reset();
    headers["X-OTA-Mode"]       = "development";
    observation.garage.bus_seen = true;
    assert(upload() == ESP_OK);
    reset(true);
    boot_state = ESP_OTA_IMG_PENDING_VERIFY;
    ota::initialize();
    assert(ota::require_protocol);
    healthy_tick(1000);
    healthy_tick(31000);
    assert(confirmations == 0 && (ota::current_attempt.issues & ota::HcpProtocol));
    // CRC noise with no valid drive broadcasts remains a failure, not successful probation.
    observation.counters.crc_errors = 10000;
    healthy_tick(32000);
    assert(confirmations == 0 && (ota::current_attempt.issues & ota::HcpProtocol));
    try {
        healthy_tick(61000);
        assert(false);
    } catch (const Restart&) {}
    assert(rollbacks == 1);
    // Polling HTTP must not starve probation, but confirming below the admission
    // reserve is forbidden even after 30 otherwise healthy seconds.
    reset();
    headers["X-OTA-Mode"] = "development";
    assert(upload() == ESP_OK);
    reset(true);
    boot_state = ESP_OTA_IMG_PENDING_VERIFY;
    ota::initialize();
    healthy_tick(1000);
    for (uint64_t t = 1250; t <= 31000; t += 250) {
        clock_ms                 = t;
        observation.published_us = t * 1000;
        ota::publish_health({clock_ms, true, true, false, false, 110000,
                             ota::largest_block_reserve_bytes - 2560, 8000});
        ota::poll();
    }
    assert(confirmations == 0 && ota::pending.load());
    assert(ota::current_attempt.issues == ota::LargestBlockReserve);
    healthy_tick(31001);
    assert(confirmations == 1 && !ota::pending.load());
    // New firmware can read a CRC-checked prior attempt after a normal restart.
    reset(true);
    ota::initialize();
    assert(ota::report_valid(ota::previous_attempt) && ota::previous_attempt.stage == 2);
    ota::retained_attempt.check ^= 1;
    ota::previous_attempt = {};
    ota::initialize();
    assert(!ota::report_valid(ota::previous_attempt));
    // A stable receiver cannot be moved back to dev, even with explicit update mode.
    reset();
    headers["X-OTA-Mode"] = "development";
    std::strcpy(description.version, "0.2.20");
    assert(upload() == ESP_FAIL && http_status == 400 && begins == 0);
    reset();
    stable_candidate();
    assert(upload() == ESP_FAIL && http_status == 400 && begins == 0 && pause_requests == 0);
    reset();
    headers["Content-Type"] = "multipart/form-data";
    assert(upload() == ESP_FAIL && http_status == 415 && begins == 0);
    reset();
    body[304] ^= 1;
    assert(upload() == ESP_FAIL && http_status == 400 && begins == 0);
    reset();
    assert(ota::try_management());
    assert(upload() == ESP_FAIL && http_status == 409 && begins == 0 && delay_calls == 25);
    ota::end_management();
    reset();
    assert(ota::try_management());
    release_management_after_delays = 3;
    assert(upload() == ESP_OK && http_status == 202 && begins == 1 &&
           release_management_after_delays == 0);
    reset();
    ota::activity.store(3);
    assert(upload() == ESP_FAIL && http_status == 409 && begins == 0 && delay_calls == 0);
    ota::activity.store(0);
    for (unsigned fault = 0; fault < 6; ++fault) {
        reset();
        begin_fail     = fault == 0;
        write_fail     = fault == 1;
        timeout_during = fault == 2;
        bus_during     = fault == 3;
        end_fail       = fault == 4;
        lose_at_end    = fault == 5;
        assert(upload() == ESP_FAIL);
        assert(!ota::busy());
        assert(ota::ticket.magic == 0);
        assert(selections == 0);
        if (fault >= 1 && fault <= 3) assert(aborts == 1);
    }
    reset();
    micro_offset             = 600;
    observation.published_us = 1000500;
    assert(upload() == ESP_OK && http_status == 202); // sub-ms worker samples remain fresh
    reset();
    check_lock = true;
    assert(upload() == ESP_OK && http_status == 202);
    assert(written == body && ends == 1 && selections == 0 && ota::busy());
    assert(ota::ticket.magic == 0x534D4F54);
    try {
        clock_ms += 1600;
        ota::poll();
        assert(false);
    } catch (const Restart&) {}
    assert(restarts == 1);
    // Simulate a reboot with RTC retained and the new app pending. RAM is fresh.
    reset(true);
    running    = &part1;
    boot_state = ESP_OTA_IMG_PENDING_VERIFY;
    std::memcpy(description.version, "0.2.21-dev", 11);
    ota::initialize();
    assert(ota::pending.load() && ota::approved_boot);
    healthy_tick(1000);
    for (uint64_t t = 1250; t < 31000; t += 250) healthy_tick(t);
    assert(confirmations == 0);
    healthy_tick(31000);
    assert(confirmations == 1 && !ota::pending.load() && stops == 1 && deletes == 1);
    // A real native confirmation error must survive the restart as a failed attempt.
    reset();
    headers["X-OTA-Mode"] = "development";
    assert(upload() == ESP_OK);
    reset(true);
    boot_state = ESP_OTA_IMG_PENDING_VERIFY;
    ota::initialize();
    confirm_fail = true;
    for (uint64_t t = 1000; t < 31000; t += 250) healthy_tick(t);
    try {
        healthy_tick(31000);
        assert(false);
    } catch (const Restart&) {}
    assert(rollbacks == 1 && ota::retained_attempt.stage == 3);
    assert(ota::retained_attempt.sdk_error == ESP_FAIL && ota::report_valid(ota::retained_attempt));
    reset();
    boot_state = ESP_OTA_IMG_PENDING_VERIFY;
    ota::initialize();
    assert(!ota::approved_boot);
    try {
        healthy_tick(61000);
        assert(false);
    } catch (const Restart&) {}
    assert(rollbacks == 1 && confirmations == 0);
    reset();
    boot_state = ESP_OTA_IMG_PENDING_VERIFY;
    ota::initialize();
    try {
        deadline_callback(nullptr);
        assert(false);
    } catch (const Restart&) {}
    assert(restarts == 1 && ota::retained_attempt.stage == 4 &&
           ota::report_valid(ota::retained_attempt));
    // Pre-verify headroom gate aborts cleanly with 503 if internal heap stays too fragmented,
    // and passes once two consecutive validation-floor samples succeed.
    reset();
    headers["X-OTA-Mode"] = "development";
    fake_free_internal    = 96000;
    fake_largest_internal = 8192; // admission uses published health; live check is below 12 KiB
    assert(upload() == ESP_FAIL && http_status == 503 && begins == 0 && !ota::transfer_active());
    assert(response.find("Insufficient internal heap for firmware upload") != std::string::npos);

    reset();
    headers["X-OTA-Mode"]      = "development";
    fake_free_internal         = 128000;
    fake_largest_internal      = 64000;
    fake_recovered_free        = 20000; // below validation floor (24 KiB)
    fake_recovered_largest     = 8192;  // below validation floor (12 KiB)
    fake_heap_recover_at_query = 5;     // drops after upload_start & before_begin
    assert(upload() == ESP_FAIL && http_status == 503 && begins == 1 && ends == 0 && aborts == 1 &&
           selections == 0 && !ota::transfer_active());
    assert(response.find("Insufficient internal heap for signature verification") !=
           std::string::npos);

    reset();
    headers["X-OTA-Mode"]      = "development";
    fake_free_internal         = 128000;
    fake_largest_internal      = 64000;
    fake_recovered_free        = 24000; // below 24 KiB (24576 B) validation floor
    fake_recovered_largest     = 12000; // below 12 KiB (12288 B) validation floor
    fake_heap_recover_at_query = 5;
    assert(upload() == ESP_FAIL && http_status == 503 && begins == 1 && ends == 0 && aborts == 1 &&
           selections == 0 && !ota::transfer_active());
    assert(response.find("Insufficient internal heap for signature verification") !=
           std::string::npos);

    reset();
    headers["X-OTA-Mode"]      = "development";
    fake_free_internal         = 128000;
    fake_largest_internal      = 64000;
    fake_dip_at_query          = 5; // dips at first validation samples (queries 5..6)
    fake_recovered_free        = ota::validation_heap_reserve_bytes;
    fake_recovered_largest     = ota::validation_largest_block_bytes;
    fake_heap_recover_at_query = 7; // recovers to exact 24 KiB / 12 KiB validation floor
    assert(upload() == ESP_OK && http_status == 202 && ends == 1 && !ota::transfer_active());
    assert(heap_query_count >= 9);

    // Second RSA-3072 verification inside esp_ota_set_boot_partition() must also enforce
    // quiesced 24 KiB / 12 KiB headroom and refresh Service::Owner across the wait: sustained low
    // heap cancels cleanly without selecting.
    owner_beats                = 0;
    fake_free_internal         = 24000;
    fake_largest_internal      = 12000;
    fake_dip_at_query          = 0;
    fake_heap_recover_at_query = 0;
    clock_ms += 1600;
    ota::poll();
    assert(selections == 0 && restarts == 0 && !ota::transfer_active() &&
           ota::phase.load() == ota::Phase::Rejected && !barrier_held && owner_beats == 20);

    // Transient heap dip at reboot_at recovers under quiesce and commits boot selection.
    reset();
    owner_beats           = 0;
    headers["X-OTA-Mode"] = "development";
    assert(upload() == ESP_OK && http_status == 202 && ends == 1 && !ota::transfer_active());
    const auto queries_before_boot = heap_query_count;
    fake_free_internal             = 128000;
    fake_largest_internal          = 64000;
    fake_dip_at_query              = queries_before_boot + 2; // dips after before_boot_select trace
    fake_recovered_free            = ota::validation_heap_reserve_bytes;
    fake_recovered_largest         = ota::validation_largest_block_bytes;
    fake_heap_recover_at_query     = queries_before_boot + 4; // recovers for 2 consecutive samples
    clock_ms += 1600;
    try {
        ota::poll();
        assert(false);
    } catch (const Restart&) {}
    assert(selections == 1 && restarts == 1 && !ota::transfer_active() && owner_beats >= 5);
    std::puts("OTA production adapter: auth/mode/header/identity gates, management exclusion, "
              "partial/time-out/bus/write/signature/commit failures, exact streaming, scheduled "
              "reboot, RTC-bound probation, confirmation and rollback passed");
#endif
}
