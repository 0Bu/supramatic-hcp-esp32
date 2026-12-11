// SPDX-License-Identifier: MIT
// Compile the actual management endpoint. No hardware/timing/signature claim.
#include "../main/hcp_ulp_migration.cpp"
#include <cassert>
#include <map>
#include <string>
#include <deque>
#include <vector>
using namespace supramatic;
using namespace supramatic::ulp_migration;
namespace {
std::map<std::string, std::string> headers;
std::string                        status, body;
esp_app_desc_t                     app{"0.7.25-dev", {}};
esp_partition_t                    partition{};
esp_ota_img_states_t               native_state = ESP_OTA_IMG_VALID;
GarageObservation                  observation;
bool management_ok = true, source_inhibit = true, authorized_ok = true, crc_ready_ok = true,
     bump_crc_on_inhibit             = false;
esp_reset_reason_t fake_reset_reason = ESP_RST_SW;
unsigned           acquired{}, released{}, cleared{};
bool               keeper_simulation{}, inject_driver_error{}, echo_tx{}, echo_corrupt{};
uint64_t           fake_clock = 1000000;
std::deque<std::vector<uint8_t>>  incoming;
std::vector<uint8_t>              active_frame;
std::vector<std::vector<uint8_t>> transmitted;
ulp::Contract                     source{}, candidate{};
ulp::ResidentLayout               layout{};
uint8_t                           binary[4]{};
} // namespace
extern "C" {
ulp::CpuRetention       hcp_ulp_retained{};
ulp::migration::Receipt hcp_ulp_migration_receipt{};
}
const esp_app_desc_t*  esp_app_get_description() { return &app; }
const esp_partition_t* esp_ota_get_running_partition() { return &partition; }
esp_err_t esp_ota_get_state_partition(const esp_partition_t*, esp_ota_img_states_t* state) {
    *state = native_state;
    return ESP_OK;
}
int64_t    esp_timer_get_time() { return keeper_simulation ? fake_clock : 1000000; }
uint64_t   rtc_time_get() { return fake_clock * 136000 / 1000000; }
uart_dev_t migration_fake_uart{true};
void       uart_ll_write_txfifo(uart_dev_t*, const uint8_t* p, size_t n) {
    transmitted.emplace_back(p, p + n);
    if (echo_tx) {
        std::vector<uint8_t> echo(p, p + n);
        if (echo_corrupt && !echo.empty()) echo.back() ^= 1;
        incoming.push_front(std::move(echo));
    }
    fake_clock += (n * 11 * 1000000 + 57599) / 57600;
}
void vTaskDelay(TickType_t ticks) {
    fake_clock += ticks * 1000;
    if (grant.load()) {
        loader_state.store(3);
        measured_release.store(100);
    }
    if (abort_candidate.load()) loader_state.store(4);
}
BaseType_t xQueueReceive(QueueHandle_t, void* out, TickType_t) {
    auto& event = *static_cast<uart_event_t*>(out);
    fake_clock += 50000;
    if (inject_driver_error) {
        inject_driver_error = false;
        event               = {UART_FRAME_ERR, 0, false};
        return pdTRUE;
    }
    if (incoming.empty()) {
        loader_state.store(4);
        return pdFALSE;
    }
    active_frame = incoming.front();
    incoming.pop_front();
    event = {UART_DATA, active_frame.size(), true};
    return pdTRUE;
}
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t) { return 0; }
BaseType_t  xQueueReset(QueueHandle_t) { return pdTRUE; }
esp_err_t   uart_flush_input(uart_port_t) { return ESP_OK; }
int         uart_read_bytes(uart_port_t, void* to, uint32_t bytes, uint32_t) {
    assert(bytes <= active_frame.size());
    std::memcpy(to, active_frame.data(), bytes);
    active_frame.erase(active_frame.begin(), active_frame.begin() + bytes);
    return bytes;
}
esp_err_t httpd_resp_set_type(httpd_req_t*, const char*) { return ESP_OK; }
esp_err_t httpd_resp_set_hdr(httpd_req_t*, const char*, const char*) { return ESP_OK; }
esp_err_t httpd_resp_set_status(httpd_req_t*, const char* text) {
    status = text;
    return ESP_OK;
}
esp_err_t httpd_resp_send(httpd_req_t*, const char* text, ssize_t) {
    body = text;
    return ESP_OK;
}
size_t httpd_req_get_hdr_value_len(httpd_req_t*, const char* name) { return headers[name].size(); }
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t*, const char* name, char* out, size_t cap) {
    const auto found = headers.find(name);
    if (found == headers.end() || found->second.size() >= cap) return ESP_FAIL;
    std::memcpy(out, found->second.c_str(), found->second.size() + 1);
    return ESP_OK;
}
namespace supramatic {
GarageObservation read_hcp_observation() { return observation; }
bool              acquire_update_inhibit() {
    ++acquired;
    if (bump_crc_on_inhibit) ++observation.counters.crc_errors;
    return source_inhibit;
}
void release_update_inhibit() { ++released; }
namespace ota {
bool busy() { return false; }
bool try_management() { return management_ok; }
void end_management() {}
void retire_kernel_restart_proof() {}
} // namespace ota
namespace ulp_update {
bool crc_ready(const GarageObservation& o, uint64_t) {
    return !o.counters.crc_errors || crc_ready_ok;
}
void reset_after_migration() { ++cleared; }
} // namespace ulp_update
namespace syslog {
bool configured() { return false; }
} // namespace syslog

namespace ulp {
const ResidentImage& resident_image(unsigned i) {
    static const ResidentImage a{source, layout, binary, sizeof(binary)};
    static const ResidentImage b{candidate, layout, binary, sizeof(binary)};
    return i ? b : a;
}
unsigned        active_resident() { return 0; }
const Contract& active_contract() { return source; }
} // namespace ulp
} // namespace supramatic
esp_reset_reason_t esp_reset_reason() { return fake_reset_reason; }
bool               authorize(const char*) { return authorized_ok; }
int                main() {
    httpd_req_t request{};
    auto        reset = [] {
        headers = {
            {"X-ULP-Mode", "development"}, {"X-ULP-Action", "same"}, {"X-ULP-Nonce", "1234abcd"}};
        status.clear();
        body.clear();
        work = {};
        used = false;
        initialized.store(false);
        requested.store(0);
        requested_crc.store(0);
        requested_cookie.store(0);
        acquired = released = cleared = 0;
        native_state                  = ESP_OTA_IMG_VALID;
        fake_reset_reason             = ESP_RST_SW;
        management_ok = source_inhibit = authorized_ok = crc_ready_ok = true;
        bump_crc_on_inhibit                                           = false;
        observation                                                   = {};
        auto& o           = observation;
        o.responder_ready = true;
        o.published_us    = 1000000;
        o.garage.bus_seen = o.garage.state_valid = o.garage.actuator_error_valid = true;
        o.garage.state = DoorState::Closed;
        o.garage.last_bus_us = o.garage.last_state_us = o.garage.last_error_us = 1000000;
        o.counters.status_polls = 10;
        auto& u                 = o.transport.ulp;
        u.enabled = u.verified_at_boot = true;
        u.cookie                       = 7;
        u.entries                      = 1;
        u.control_epoch                = 9;
        u.bit_cycles                   = 323;
        u.last_status_us               = 1000000;
    };
    reset();
    hcp_ulp_migration_receipt = {};
    hcp_ulp_migration_receipt.phase = m::Keeper; // Torn warm record, including a zero magic.
    initialize();
    assert(!motion_allowed() && snapshot().error == 20);
    // Pending OTA entry clears uninitialized non-magic RTC memory from non-bridge firmware.
    reset();
    native_state                    = ESP_OTA_IMG_PENDING_VERIFY;
    hcp_ulp_migration_receipt       = {};
    hcp_ulp_migration_receipt.magic = 0xdeadbeefU;
    hcp_ulp_migration_receipt.phase = m::Keeper;
    initialize();
    assert(motion_allowed() && snapshot().magic == 0 && snapshot().error == 0);
    const m::Receipt empty_receipt{};
    assert(std::memcmp(&hcp_ulp_migration_receipt, &empty_receipt, offsetof(m::Receipt, check)) ==
                          0);
    // A torn record carrying the migration magic still fails closed even on pending OTA entry.
    reset();
    native_state                    = ESP_OTA_IMG_PENDING_VERIFY;
    hcp_ulp_migration_receipt       = {};
    hcp_ulp_migration_receipt.magic = 0x554d4731U;
    hcp_ulp_migration_receipt.phase = m::Keeper;
    initialize();
    assert(!motion_allowed() && snapshot().error == 20);
    // A valid sealed migration receipt survives a pending OTA reboot.
    reset();
    native_state                              = ESP_OTA_IMG_PENDING_VERIFY;
    hcp_ulp_migration_receipt                 = {};
    hcp_ulp_migration_receipt.magic           = 0x554d4731U;
    hcp_ulp_migration_receipt.nonce           = 0x0ea33fb0U;
    hcp_ulp_migration_receipt.phase           = m::Passed;
    hcp_ulp_migration_receipt.source_index    = 0;
    hcp_ulp_migration_receipt.target_index    = 1;
    hcp_ulp_migration_receipt.source_cookie   = 10;
    hcp_ulp_migration_receipt.target_cookie   = 20;
    hcp_ulp_migration_receipt.owner_confirmed = 1;
    hcp_ulp_migration_receipt.check = m::checksum(hcp_ulp_migration_receipt);
    initialize();
    assert(snapshot().magic == 0x554d4731U && snapshot().phase == m::Passed &&
                          snapshot().nonce == 0x0ea33fb0U);
    // A recognizable trial with a damaged identifier retains its inhibit on pending OTA entry.
    reset();
    native_state = ESP_OTA_IMG_PENDING_VERIFY;
    hcp_ulp_migration_receipt.magic ^= 1U;
    initialize();
    assert(!motion_allowed() && snapshot().phase == m::Failed && snapshot().error == 20 &&
                          snapshot().nonce == 0x0ea33fb0U);
    // Cold boot clears any uninitialized RTC memory.
    reset();
    fake_reset_reason               = ESP_RST_POWERON;
    hcp_ulp_migration_receipt.magic = 0xdeadbeefU;
    hcp_ulp_migration_receipt.phase = m::Keeper;
    initialize();
    assert(motion_allowed() && snapshot().magic == 0 && snapshot().error == 0);
    reset();
    request.content_len = 1;
    assert(probe(&request, "session", authorize) == ESP_FAIL);
    assert(requested.load() == 0);
    request.content_len = 0;
    for (unsigned bad = 0; bad < 10; ++bad) {
        reset();
        if (bad == 0) authorized_ok = false;
        if (bad == 1) native_state = ESP_OTA_IMG_PENDING_VERIFY;
        if (bad == 2) headers.erase("X-ULP-Mode");
        if (bad == 3) headers["X-ULP-Mode"] = "production";
        if (bad == 4) headers["X-ULP-Nonce"] = "00000000";
        if (bad == 5) headers["X-ULP-Nonce"] = "1234abcg";
        if (bad == 6) headers["X-ULP-Action"] = "candidate";
        if (bad == 7) management_ok = false;
        if (bad == 8) observation.garage.state = DoorState::Opening;
        if (bad == 9) source_inhibit = false;
        probe(&request, "session", authorize);
        assert(status != "202 Accepted" && requested.load() == 0 && cleared == 0);
    }
    reset();
    probe(&request, "session", authorize);
    assert(status == "202 Accepted" && requested.load() == 0x1234abcd && acquired == 1);
    probe(&request, "session", authorize);
    assert(status == "409 Conflict");
    // A sealed but incomplete or failed receipt cannot be owner-confirmed.
    for (auto phase : {m::Preparing, m::Keeper, m::Installed, m::Observing, m::Failed}) {
        reset();
        work.magic                 = 0x554d4731;
        work.nonce                 = 0x1234abcd;
        work.phase                 = phase;
        work.source_cookie         = 7;
        work.target_cookie         = 8;
        work.check                 = m::checksum(work);
        headers["X-ULP-Action"]    = "confirm";
        headers["X-Confirm-Drive"] = "NORMAL_NO_07";
        probe(&request, "session", authorize);
        assert(status == "409 Conflict" && cleared == 0 && released == 0);
    }
    reset();
    work.magic         = 0x554d4731;
    work.nonce         = 0x1234abcd;
    work.phase         = m::Passed;
    work.source_cookie = 7;
    work.target_cookie = 8;
    work.bit_cycles    = 323;
    work.tick_hz       = 136000;
    work.keeper_status = work.keeper_replies = work.target_status = 3;
    work.source_gap_ticks = work.maximum_gap_ticks = 30000;
    work.takeover_us                               = 60;
    work.release_us                                = 150;
    work.check                                     = m::checksum(work);
    hcp_ulp_retained.owner.cookie                  = 8;
    observation.transport.ulp.cookie               = 8;
    headers["X-ULP-Action"]                        = "confirm";
    probe(&request, "session", authorize);
    assert(status == "409 Conflict" && cleared == 0);
    headers["X-Confirm-Drive"] = "NORMAL_NO_07";
    probe(&request, "session", authorize);
    assert(status == "200 OK" && cleared == 1 && released == 1 && work.owner_confirmed == 1);
    assert(motion_allowed());
    probe(&request, "session", authorize);
    assert(status == "200 OK" && cleared == 1 && released == 1);
    // The next explicit candidate trial needs a different nonce and the accepted
    // same-kernel proof. It never inherits the previous OTA root receipt.
    headers["X-ULP-Action"] = "candidate";
    headers["X-ULP-Nonce"]  = "1234abce";
    ++app.app_elf_sha256[0];
    probe(&request, "session", authorize);
    assert(status == "409 Conflict" && requested.load() == 0);
    --app.app_elf_sha256[0];
    ++observation.transport.ulp.cookie;
    probe(&request, "session", authorize);
    assert(status == "409 Conflict" && requested.load() == 0);
    --observation.transport.ulp.cookie;
    ++source.binary_sha[0];
    probe(&request, "session", authorize);
    assert(status == "409 Conflict" && requested.load() == 0);
    --source.binary_sha[0];
    probe(&request, "session", authorize);
    assert(status == "202 Accepted" && requested_target.load() == 1 && cleared == 1);
    char      json[768];
    const int n = status_json(json, sizeof(json));
    assert(n > 0 && static_cast<size_t>(n) < sizeof(json));
    assert(std::strstr(json, "\"ota_granted\":false"));
    work.phase              = m::Failed;
    work.error              = 12;
    work.owner_confirmed    = 0;
    work.target_sha[0]      = 1;
    work.check              = m::checksum(work);
    headers["X-ULP-Action"] = "recover";
    headers["X-ULP-Nonce"]  = "1234abcd";
    requested.store(0);
    probe(&request, "session", authorize);
    assert(status == "200 OK" && m::recovered(work) && !m::passed(work) && work.error == 12);
    assert(cleared == 2 && released == 2 && motion_allowed());
    probe(&request, "session", authorize);
    assert(cleared == 2 && released == 2);
    headers["X-ULP-Action"] = "candidate";
    headers["X-ULP-Nonce"]  = "1234abcf";
    probe(&request, "session", authorize);
    assert(status == "409 Conflict" && requested.load() == 0);
    // Steady historical ULP CRC counts require crc_ready() and must not increment during inhibit.
    reset();
    observation.counters.crc_errors = 1;
    crc_ready_ok                    = false;
    probe(&request, "session", authorize);
    assert(status == "409 Conflict" && requested.load() == 0);
    reset();
    observation.counters.crc_errors = 1;
    crc_ready_ok                    = true;
    bump_crc_on_inhibit             = true;
    probe(&request, "session", authorize);
    assert(status == "409 Conflict" && released == 1 && requested.load() == 0);
    reset();
    observation.counters.crc_errors = 1;
    crc_ready_ok                    = true;
    probe(&request, "session", authorize);
    assert(status == "202 Accepted" && requested_crc.load() == 1 && requested_cookie.load() == 7);
    work.magic         = 0x554d4731;
    work.nonce         = 0x1234abcd;
    work.phase         = m::Passed;
    work.source_cookie = 7;
    work.target_cookie = 8;
    work.bit_cycles    = 323;
    work.tick_hz       = 136000;
    work.keeper_status = work.keeper_replies = work.target_status = 3;
    work.source_gap_ticks = work.maximum_gap_ticks = 30000;
    work.takeover_us                               = 60;
    work.release_us                                = 150;
    work.check                                     = m::checksum(work);
    hcp_ulp_retained.owner.cookie                  = 8;
    observation.transport.ulp.cookie               = 8;
    headers["X-ULP-Action"]                        = "confirm";
    headers["X-Confirm-Drive"]                     = "NORMAL_NO_07";
    crc_ready_ok                                   = false;
    probe(&request, "session", authorize);
    assert(status == "409 Conflict" && work.owner_confirmed == 0);
    crc_ready_ok = true;
    probe(&request, "session", authorize);
    assert(status == "200 OK" && work.owner_confirmed == 1 && motion_allowed());
    headers["X-ULP-Action"] = "candidate";
    headers["X-ULP-Nonce"]  = "1234abce";
    probe(&request, "session", authorize);
    assert(status == "202 Accepted" && requested_target.load() == 1 && requested_crc.load() == 1 &&
                          requested_cookie.load() == 8);
    work.phase              = m::Failed;
    work.error              = 12;
    work.owner_confirmed    = 0;
    work.target_sha[0]      = 1;
    work.check              = m::checksum(work);
    headers["X-ULP-Action"] = "recover";
    headers["X-ULP-Nonce"]  = "1234abcd";
    requested.store(0);
    crc_ready_ok = false;
    probe(&request, "session", authorize);
    assert(status == "409 Conflict" && !motion_allowed());
    crc_ready_ok = true;
    probe(&request, "session", authorize);
    assert(status == "200 OK" && m::recovered(work) && motion_allowed());
    // Execute the actual neutral keeper against UART events. Hardware timing
    // and the other core's loader remain explicit failure adapters.
    auto frame = [] {
        std::vector<uint8_t> p = {2, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0,
                                  2, 4,    0x12, 3,    0, 0, 0,    0};
        hcp::append_crc(p.data(), 15, p.size());
        return p;
    };
    for (unsigned scenario = 0; scenario < 9; ++scenario) {
        keeper_simulation = true;
        echo_tx           = scenario >= 7;
        echo_corrupt      = scenario == 8;
        fake_clock        = 1000000;
        transmitted.clear();
        incoming.clear();
        abort_candidate.store(false);
        grant.store(0);
        loader_state.store(2);
        inject_driver_error = scenario == 2;
        if (scenario != 3) {
            std::vector<uint8_t> feedback(23);
            const uint8_t        header[] = {0, 0x10, 0x9d, 0x31, 0, 7, 14};
            std::memcpy(feedback.data(), header, sizeof(header));
            feedback[11] = scenario == 4 ? 1 : 0x40;
            hcp::append_crc(feedback.data(), 21, feedback.size());
            incoming.push_back(feedback);
        }
        incoming.push_back(frame());
        incoming.push_back(frame());
        incoming.push_back(frame());
        if (scenario == 1 || scenario == 6) incoming.back().back() ^= 1;
        if (scenario == 6) incoming.push_back(frame());
        m::Receipt r{};
        if (scenario == 6) r.restored = 1;
        if (scenario == 5) {
            r.keeper_errors  = 1;
            r.keeper_status  = 4;
            r.keeper_replies = 4;
        }
        r.source_last_status_ticks = rtc_time_get();
        r.source_gap_ticks         = 30000;
        const bool passed          = neutral_keeper(r, scenario == 6);
        assert(passed == (scenario == 0 || scenario == 5 || scenario == 6 || scenario == 7));
        if (scenario == 0 || scenario == 5 || scenario == 6 || scenario == 7) {
            assert(r.keeper_status == (scenario == 5 ? 7U : 3U) &&
                                  r.keeper_replies == r.keeper_status && r.maximum_gap_ticks <= 30000);
            if (scenario == 7) assert(r.keeper_errors == 0 && grant.load() == 1);
        } else {
            if (scenario <= 2 || scenario == 8) assert(r.keeper_errors);
            assert(!grant.load());
        }
        for (const auto& reply : transmitted) {
            assert(reply.size() == 21 && hcp::crc_valid(reply.data(), reply.size()));
            assert(hcp::get_u16(reply.data() + 7) == 0 && hcp::get_u16(reply.data() + 9) == 0);
        }
    }
    echo_tx      = false;
    echo_corrupt = false;
    {
        auto base_prior = [] {
            m::Receipt p{};
            p.magic            = 0x554d4731;
            p.nonce            = 0x0ea33fb0;
            p.phase            = m::Passed;
            p.source_index     = 0;
            p.target_index     = 1;
            p.source_cookie    = 10;
            p.target_cookie    = 20;
            p.bit_cycles       = 320;
            p.tick_hz          = 136000;
            p.source_gap_ticks = 10808;
            p.keeper_status = p.keeper_replies = p.target_status = 3;
            p.maximum_gap_ticks                                  = 10656;
            p.takeover_us                                        = 394;
            p.release_us                                         = 411;
            p.owner_confirmed                                    = 1;
            std::memset(p.source_sha, 0x11, 32);
            std::memset(p.target_sha, 0x22, 32);
            p.check = m::checksum(p);
            return p;
        };
        uint8_t active_sha[32]{};
        std::memset(active_sha, 0x22, 32);

        // 1. Fresh `same` after an earlier confirmed `candidate` migration must ignore prior limit.
        {
            const auto prior = base_prior();
            m::Receipt r{};
            r.source_index     = 0;
            r.target_index     = 0;
            r.source_cookie    = 20;
            r.source_gap_ticks = 31222;
            assert(apply_same_baseline(r, prior, active_sha));
            assert(r.error == 0 && r.source_gap_ticks == 31222);
        }
        // 2. Fresh `same` after an earlier confirmed `same` proof must not inherit prior limit.
        {
            auto prior         = base_prior();
            prior.target_index = 0;
            std::memset(prior.source_sha, 0x22, 32);
            prior.check = m::checksum(prior);
            m::Receipt r{};
            r.source_index     = 0;
            r.target_index     = 0;
            r.source_cookie    = 20;
            r.source_gap_ticks = 31222;
            assert(apply_same_baseline(r, prior, active_sha));
            assert(r.error == 0 && r.source_gap_ticks == 31222);
        }
        // 3. `candidate` after confirmed `same` fails with error 15 if gap exceeds same baseline.
        {
            auto prior         = base_prior();
            prior.target_index = 0;
            std::memset(prior.source_sha, 0x22, 32);
            prior.check = m::checksum(prior);
            m::Receipt r{};
            r.source_index     = 0;
            r.target_index     = 1;
            r.source_cookie    = 20;
            r.source_gap_ticks = 31222;
            assert(!apply_same_baseline(r, prior, active_sha));
            assert(r.error == 15 && r.source_gap_ticks == 10808);
        }
        // 4. `candidate` after confirmed `same` inherits baseline and passes when gap <= limit.
        {
            auto prior         = base_prior();
            prior.target_index = 0;
            std::memset(prior.source_sha, 0x22, 32);
            prior.check = m::checksum(prior);
            m::Receipt r{};
            r.source_index     = 0;
            r.target_index     = 1;
            r.source_cookie    = 20;
            r.source_gap_ticks = 10600;
            assert(apply_same_baseline(r, prior, active_sha));
            assert(r.error == 0 && r.source_gap_ticks == 10808);
            // The final source report can arrive later than the initial snapshot.
            assert(observe_source_gap(r, 10808));
            assert(!observe_source_gap(r, 10809) && r.error == 15 && r.source_gap_ticks == 10808);
            r.error = 0;
            ++r.source_cookie;
            assert(!apply_same_baseline(r, prior, active_sha) && r.error == 16);
            r.target_index = r.source_index;
            r.error        = 0;
            assert(apply_same_baseline(r, prior, active_sha) && r.error == 0);
            assert(observe_source_gap(r, 10809) && r.source_gap_ticks == 10809);
        }
    }
    std::puts("ULP migration endpoint: auth, dev mode, confirmed boot, fresh rest, one-shot "
                                            "admission, owner evidence and neutral UART/fault handling passed");
}
