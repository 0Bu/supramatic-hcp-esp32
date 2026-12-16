// SPDX-License-Identifier: MIT
// Actual provisioning owner and setup-code response against SDK adapters; no NVS or HAP proof.
#include "logic/setup_config.hpp"
#include "logic/light_target.hpp"
#include "logic/setup_form.hpp"
#include "logic/lan_session.hpp"
#include "logic/network_watch.hpp"
#include "logic/mcp.hpp"
#include "board_profile.hpp"
#include "matter_setup.hpp"
#include "ota.hpp"
#include "syslog.hpp"
#include "diagnostics.hpp"
#include "logic/wifi_rollback.hpp"
#include "esp_http_server.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>

struct FakeAppDescription {
    char version[32] = "0.3.8-dev";
} app_description;
const FakeAppDescription* esp_app_get_description() { return &app_description; }

namespace supramatic {
void publish_control_fault(bool) {}
} // namespace supramatic
namespace supramatic::ota {
bool update_busy{};
bool busy() { return update_busy; }
bool transfer_active() noexcept { return update_busy; }
bool try_management() { return !update_busy; }
void end_management() {}
} // namespace supramatic::ota
namespace supramatic::syslog {
unsigned     saves{}, verifications{};
bool         fail_save{};
Config       target;
VerifyResult next_verify{ProbeReason::Ok, 0, false};
bool         configure(const Config& config) {
    ++saves;
    if (fail_save) return false;
    target = config;
    return true;
}
VerifyResult verify_target(const Config& config, bool (*cancel)()) {
    ++verifications;
    if (cancel && cancel()) return {ProbeReason::Pending, ECANCELED, true};
    if (!config.server[0]) return {ProbeReason::None, 0, false};
    return next_verify;
}
} // namespace supramatic::syslog
namespace supramatic::setup {
#include "home_management_types.inc"
Config       config;
DoorCardName door_name, stored_door_name;
bool         door_name_loaded{true}, fail_name_save{};
unsigned     door_name_writes{};
esp_err_t    load_door_name(DoorCardName& out) {
    out = stored_door_name;
    return ESP_OK;
}
esp_err_t save_door_name(const DoorCardName& value) {
    ++door_name_writes;
    if (fail_name_save) return ESP_FAIL;
    stored_door_name = value;
    return ESP_OK;
}
bool          storage_fault{}, waiting_for_stop{};
uint64_t      clock_ms{}, trial_started{}, next_checkpoint{}, lease_since{};
RollbackWatch rollback_watch;
const char*   operation = "idle";
char          lan_token[33]{};
unsigned      writes{}, unpairs{}, verifiers{};
struct FakeBackend {
    esp_err_t storage{ESP_OK};
    bool      ready{true};
    unsigned  paired{};
    esp_err_t storageError() { return storage; }
    bool      hapReady() { return ready; }
    unsigned  pairedControllerCount() { return paired; }
    esp_err_t unpairChecked() {
        ++unpairs;
        paired = 0;
        return ESP_OK;
    }
    esp_err_t setPairingCodeChecked(const char*) {
        ++verifiers;
        return ESP_OK;
    }
} backend;
namespace hap_backend {
struct Fault {
    bool load() { return backend.storage != ESP_OK; }
} storage_fault;
bool        ready() { return backend.hapReady(); }
unsigned    paired() { return backend.paired; }
const char* serial() { return "AABBCCDDEEFF"; }
esp_err_t   unpair() { return backend.unpairChecked(); }
esp_err_t   set_code(const char* code) { return backend.setPairingCodeChecked(code); }
} // namespace hap_backend
struct HapQR {
    const char* get(uint32_t, const char*, int) { return "X-HM://0023ISYWYABCD"; }
};
uint64_t now_ms() { return clock_ms; }
void     random_code(char (&output)[9]) { std::memcpy(output, "24681357", 9); }
bool     persist(Config next) {
    ++writes;
    config = next;
    return true;
}
bool        reconnect() { return true; }
std::string supplied_token, response;
int         http_status{};
esp_err_t   error(httpd_req_t*, int status, const char*) {
    http_status = status;
    response.clear();
    return ESP_FAIL;
}
esp_err_t reply(httpd_req_t*, int status, const char* body) {
    http_status = status;
    response    = body;
    return ESP_OK;
}
#include "home_management_methods.inc"
} // namespace supramatic::setup

size_t httpd_req_get_hdr_value_len(httpd_req_t*, const char*) {
    return supramatic::setup::supplied_token.size();
}
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t*, const char*, char* output, size_t size) {
    const auto& supplied = supramatic::setup::supplied_token;
    if (supplied.size() >= size) return ESP_FAIL;
    std::memcpy(output, supplied.c_str(), supplied.size() + 1);
    return ESP_OK;
}
using namespace supramatic::setup;
Request lan(FormAction action) {
    Request req{};
    req.sequence = 123;
    req.action   = action;
    std::memcpy(req.token, lan_token, sizeof(req.token));
    return req;
}
void no_writes(unsigned previous) { assert(writes + unpairs + verifiers == previous); }
void check_door_status_age(httpd_req_t* req) {
    View                          view{};
    supramatic::GarageObservation observation{};
    auto&                         garage = observation.garage;
    // The setup owner publishes before the 32-bit millisecond rollover. HTTP serves the view after
    // it.
    clock_ms                    = static_cast<uint64_t>(UINT32_MAX) + 100;
    view.uptime                 = clock_ms - 300;
    const uint64_t owner_us     = view.uptime * 1000;
    observation.published_us    = owner_us;
    observation.responder_ready = true;
    auto expect_age             = [&](const char* json_age) {
        set_door_feedback(view, observation, owner_us);
        assert(send_status(req, view) == ESP_OK);
        assert(response.find(std::string("\"age_ms\":") + json_age + ",") != std::string::npos);
    };
    expect_age("null"); // No bus contact.
    garage.bus_seen    = true;
    garage.last_bus_us = owner_us + 1;
    expect_age("null"); // Future observation.
    garage.last_bus_us = 0;
    expect_age("4294967395"); // Known contact at boot, now disconnected.
    garage.last_bus_us = owner_us;
    expect_age("300"); // Poll without motor feedback.
    garage.state       = supramatic::DoorState::Closed;
    garage.state_valid = garage.position_valid = garage.light_valid = garage.actuator_error_valid =
        true;
    garage.last_state_us = garage.last_position_us = garage.last_light_us = garage.last_error_us =
        owner_us;
    // A recent poll cannot refresh any published motor field. Its age includes 300 ms in the cache.
    using supramatic::GarageSnapshot;
    for (const auto stamp : {&GarageSnapshot::last_state_us, &GarageSnapshot::last_position_us,
                             &GarageSnapshot::last_light_us, &GarageSnapshot::last_error_us}) {
        garage.*stamp = owner_us - 1'900'000;
        expect_age("2200");
        garage.*stamp = owner_us;
    }
    // Expired fields are omitted. Only values still published contribute to the age.
    garage.last_light_us = owner_us - 2'001'000;
    expect_age("300");
    assert(response.find("\"light\":null") != std::string::npos);
    observation.responder_ready = false;
    garage.last_state_us        = owner_us - 1'900'000;
    expect_age("300"); // OTA must see actual contact age when the bus worker is unavailable.
    assert(response.find("\"bus_seen\":false") != std::string::npos);
}
int main() {
    std::memcpy(config.code, "13579246", 9);
    std::memcpy(config.active.ssid, "saved-network", 14);
    config.pairing_pending = 0;
    std::memset(lan_token, 'a', 32);
    View view{};
    view.hap_ready = true;
    std::memcpy(view.code, config.code, sizeof(view.code));
    std::memcpy(view.lan_token, lan_token, sizeof(view.lan_token));
    supplied_token = lan_token;
    httpd_req_t req;
    const auto  original = config;
    Request     logging  = lan(FormAction::Syslog);
    assert(supramatic::syslog::parse_config("192.0.2.8", "1514", logging.syslog_target));
    backend.paired = 2;
    auto denied    = logging;
    denied.token[0] ^= 1;
    assert(execute(denied).status == 403 && supramatic::syslog::saves == 0);
    supramatic::ota::update_busy = true;
    assert(execute(logging).status == 409 && supramatic::syslog::saves == 0);
    supramatic::ota::update_busy = false;
    denied                       = logging;
    denied.syslog_target.port    = 0;
    assert(execute(denied).status == 400 && supramatic::syslog::saves == 0);
    assert(execute(logging).status == 200 && supramatic::syslog::saves == 1);
    Request domain_logging = lan(FormAction::Syslog);
    assert(supramatic::syslog::parse_config("syslog.example.com", "1514",
                                            domain_logging.syslog_target));
    assert(execute(domain_logging).status == 200 && supramatic::syslog::saves == 2);
    assert(std::strcmp(supramatic::syslog::target.server, "syslog.example.com") == 0 &&
           supramatic::syslog::target.port == 1514);
    supramatic::syslog::fail_save = true;
    assert(execute(logging).status == 503 && !storage_fault);
    supramatic::syslog::fail_save = false;

    // Save-time DNS/TCP preflight rejects unreachable targets before dispatching to owner.
    {
        httpd_req_t                probe_req{};
        View                       offline{};
        supramatic::syslog::Config empty_cfg{};
        supramatic::syslog::Config domain_cfg{};
        assert(supramatic::syslog::parse_config("syslog.example.com", "514", domain_cfg));

        const unsigned calls_before = supramatic::syslog::verifications;
        assert(verify_syslog_save_target(&probe_req, offline, empty_cfg) == ESP_OK);
        assert(supramatic::syslog::verifications == calls_before);

        assert(verify_syslog_save_target(&probe_req, offline, domain_cfg) == ESP_FAIL &&
               http_status == 503);

        offline.connected            = true;
        supramatic::ota::update_busy = true;
        assert(verify_syslog_save_target(&probe_req, offline, domain_cfg) == ESP_FAIL &&
               http_status == 409);
        supramatic::ota::update_busy = false;

        supramatic::syslog::next_verify = {supramatic::syslog::ProbeReason::Dns, EHOSTUNREACH,
                                           false};
        assert(verify_syslog_save_target(&probe_req, offline, domain_cfg) == ESP_FAIL &&
               http_status == 502);

        supramatic::syslog::next_verify = {supramatic::syslog::ProbeReason::Refused, ECONNREFUSED,
                                           false};
        assert(verify_syslog_save_target(&probe_req, offline, domain_cfg) == ESP_FAIL &&
               http_status == 502);

        supramatic::syslog::next_verify = {supramatic::syslog::ProbeReason::Timeout, ETIMEDOUT,
                                           false};
        assert(verify_syslog_save_target(&probe_req, offline, domain_cfg) == ESP_FAIL &&
               http_status == 504);

        supramatic::syslog::next_verify = {supramatic::syslog::ProbeReason::Unreachable,
                                           ENETUNREACH, false};
        assert(verify_syslog_save_target(&probe_req, offline, domain_cfg) == ESP_FAIL &&
               http_status == 502);

        supramatic::syslog::next_verify = {supramatic::syslog::ProbeReason::Pending, ECANCELED,
                                           true};
        assert(verify_syslog_save_target(&probe_req, offline, domain_cfg) == ESP_FAIL &&
               http_status == 409);

        supramatic::syslog::next_verify = {supramatic::syslog::ProbeReason::Ok, 0, false};
        assert(verify_syslog_save_target(&probe_req, offline, domain_cfg) == ESP_OK);
    }
    assert(std::memcmp(&original, &config, sizeof(config)) == 0 && backend.paired == 2);
    no_writes(0);
    Request naming = lan(FormAction::DoorName);
    assert(normalize_door_name("Garage \"Nord\"\\ é", naming.door_name));
    denied = naming;
    denied.token[0] ^= 1;
    assert(execute(denied).status == 403 && door_name_writes == 0);
    supramatic::ota::update_busy = true;
    assert(execute(naming).status == 409 && door_name_writes == 0);
    supramatic::ota::update_busy = false;
    assert(execute(naming).status == 200 && door_name_writes == 1 && door_name == naming.door_name);
    assert(execute(naming).status == 200 && door_name_writes == 1);
    Request clear  = lan(FormAction::DoorName);
    fail_name_save = true;
    assert(execute(clear).status == 503 && door_name == naming.door_name && !storage_fault);
    fail_name_save = false;
    assert(execute(clear).status == 200 && door_name_writes == 3 && door_name == DoorCardName{});
    assert(std::memcmp(&original, &config, sizeof(config)) == 0 && backend.paired == 2);
    no_writes(0);

    backend.paired = 0;
    // No button or AP window: an unpaired accessory offers its code for as long as needed.
    for (const uint64_t elapsed : {0ULL, 300000ULL, 3600000ULL, 86400000ULL}) {
        clock_ms = elapsed;
        assert(send_pairing(&req, view) == ESP_OK && http_status == 200);
        assert(response.find("135-79-246") != std::string::npos);
    }
    no_writes(0);
    // UI management requires the session and source, never a physical gesture.
    Request wrong = lan(FormAction::Rotate);
    wrong.token[0] ^= 1;
    assert(execute(wrong).status == 403);
    supplied_token = std::string(32, 'z');
    assert(send_pairing(&req, view) == ESP_FAIL && http_status == 403 && response.empty());
    supplied_token = lan_token;
    no_writes(0);
    assert(execute(lan(FormAction::Rotate)).status == 200 && writes == 2 && verifiers == 1);
    assert(std::string(config.active.ssid) == "saved-network");
    // Pairing hides the code; code rotation cannot discard an existing pairing.
    backend.paired = 2;
    view.paired    = 2;
    std::memset(view.code, 0, sizeof(view.code));
    assert(send_pairing(&req, view) == ESP_FAIL && http_status == 409 && response.empty());
    const unsigned previous = writes + unpairs + verifiers;
    assert(execute(lan(FormAction::Rotate)).status == 409);
    no_writes(previous);
    assert(execute(lan(FormAction::Unpair)).status == 200 && unpairs == 1 && backend.paired == 0);
    assert(std::string(config.active.ssid) == "saved-network");
    view.paired = 0;
    std::memcpy(view.code, config.code, sizeof(view.code));
    assert(send_pairing(&req, view) == ESP_OK && response.find("246-81-357") != std::string::npos);
    const unsigned after_unpair = writes + unpairs + verifiers;
    assert(execute(lan(FormAction::Unpair)).status == 409);
    no_writes(after_unpair);
    storage_fault = true;
    assert(execute(lan(FormAction::Rotate)).status == 503);
    storage_fault   = false;
    backend.storage = ESP_FAIL;
    assert(execute(lan(FormAction::Rotate)).status == 503);
    backend.storage = ESP_OK;
    view.hap_ready  = false;
    assert(send_pairing(&req, view) == ESP_FAIL && http_status == 503 && response.empty());
    no_writes(after_unpair);
    view.uptime = 100;
    clock_ms    = 601;
    assert(send_status(&req, view) == ESP_FAIL && http_status == 503);
    check_door_status_age(&req);
    view.connected          = true;
    view.network.associated = view.network.gateway_verified = true;
    view.network.rssi                                       = -48;
    view.network.channel                                    = 14;
    std::strcpy(view.network.ssid, "Garage \"<Lab>\"\\ é");
    view.network.wifi_standard = "Wi-Fi 4";
    view.network.reconnects = view.network.lease_losses = view.network.dhcp_restarts = UINT32_MAX;
    view.network.recovery_requests = view.network.recovery_failures = UINT32_MAX;
    view.network.probe_at_ms = clock_ms = view.uptime = UINT64_MAX;
    view.network.last_disconnect_reason               = 212;
    view.network.probe                                = supramatic::network::Probe::Unavailable;
    view.network.recovery = supramatic::network::Reason::AssociationTimeout;
    view.paired = view.free_internal = view.largest_internal = UINT32_MAX;
    view.homekit_confirmed                                   = true;
    std::strcpy(view.homekit_serial, "AABBCCDDEEFF");
    view.matter_fabrics = UINT32_MAX;
    std::memset(view.hostname, 'h', sizeof(view.hostname) - 1);
    std::memset(app_description.version, 'v', sizeof(app_description.version) - 1);
    std::strcpy(view.ip, "255.255.255.255");
    view.operation          = "matter_wifi_saved";
    view.fault              = true;
    view.matter             = "error";
    view.matter_fault       = "leave_event_create";
    view.matter_fault_code  = UINT32_MAX;
    view.door_light_control = {true, true, UINT64_MAX};
    view.door_control       = {true, true, 42, UINT64_MAX, true, 66};
    view.door_receipt       = {UINT32_MAX, supramatic::DoorCommand::Position,
                               supramatic::DoorReceiptState::DirectionObserved};
    assert(send_status(&req, view) == ESP_OK && http_status == 200);
    assert(response.find("\"age_ms\":null,") != std::string::npos);
    assert(normalize_door_name(std::string(door_name_max_bytes, '"'), view.door_name));
    assert(send_status(&req, view) == ESP_OK && http_status == 200);
    assert(supramatic::json::json_syntax_valid(response.data(), response.size()));
    view.door_name = naming.door_name;
    assert(send_status(&req, view) == ESP_OK && http_status == 200);
    assert(response.find("\"target_position_200\":66") != std::string::npos);
    assert(response.find("\"light_pending\":true,\"light_target\":true,\"light_revision\":"
                         "\"18446744073709551615\"") != std::string::npos);
    assert(response.find("\"storage_error\":true") != std::string::npos);
    assert(response.find("\"command_receipt\":{\"revision\":4294967295,\"command\":\"position\","
                         "\"state\":\"direction_observed\"}") != std::string::npos);
    assert(
        response.find("\"matter_fault\":\"leave_event_create\",\"matter_fault_code\":4294967295") !=
        std::string::npos);
    std::printf("STATUS_JSON %s\n", response.c_str());
    std::memset(view.network.ssid, 0x01, sizeof(view.network.ssid) - 1);
    assert(send_status(&req, view) == ESP_OK);
    assert(response.find("\\u0001") != std::string::npos);
    view.network.ssid[0] = static_cast<char>(0xff);
    assert(send_status(&req, view) == ESP_OK);
    assert(response.find("\"ssid\":null") != std::string::npos);
    view.connected            = false;
    view.network.associated   = false;
    view.homekit_confirmed    = false;
    view.homekit_serial[0]    = 0;
    view.matter_fabrics       = 0;
    view.door_name            = {};
    view.door_receipt         = {};
    view.door_control.pending = false;
    assert(send_status(&req, view) == ESP_OK);
    assert(response.find("\"target_position_200\":null") != std::string::npos);
    assert(response.find("\"command_receipt\":null") != std::string::npos);
    view.door_control = {true, true, 43, UINT64_MAX, false, 66};
    assert(send_status(&req, view) == ESP_OK);
    assert(response.find("\"target_position_200\":null") != std::string::npos);
    std::printf("STATUS_JSON %s\n", response.c_str());
    std::puts(
        "Home management: untimed unpaired code access, paired-code rejection, UI rotation/unpair, "
        "preserved Wi-Fi, session checks and storage failures passed");
}
