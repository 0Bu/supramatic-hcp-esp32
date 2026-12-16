// SPDX-License-Identifier: MIT
// HTTP/rollback patterns adapted from tesla-key-esp32 (same author; see docs/REUSE.md); Wi-Fi setup
// is Matter-only. See docs/REUSE.md. The project owns STA; native HAP serializes its database and
// management jobs.
#include "provisioning.hpp"
#include "setup_store.hpp"
#include "matter_setup.hpp"
#include "network_health.hpp"
#include "logic/setup_form.hpp"
#include "logic/http_address.hpp"
#include "logic/http_body.hpp"
#include "logic/lan_session.hpp"
#include "logic/wifi_rollback.hpp"
#include "logic/setup_button.hpp"
#include "hap_backend.hpp"
#include "logic/homekit_qr.hpp"
#include "esp_event.h"
#include "native_wifi.hpp"
#include "status_led.hpp"
#include "board_profile.hpp"
#include "diagnostics.hpp"
#include "logic/diagnostic_report.hpp"
#include "mcp_server.hpp"
#include "logic/mcp.hpp"
#include "ota.hpp"
#ifdef SUPRAMATIC_STABLE_OTA
#include "ota_release.hpp"
#endif
#include "syslog.hpp"
#include "monitoring.hpp"
#include "hcp_bus_esp32.hpp"
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
#include "hcp_ulp_migration.hpp"
#endif
#include "esp_http_server.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "mdns.h"
#include "esp_system.h"
#include "nvs.h"
#include "driver/gpio.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <new>
#include <string_view>

namespace supramatic::setup {
namespace {
Config                config;
DoorCardName          door_name;
bool                  door_name_loaded{};
bool                  storage_fault{}, initialized{}, http_failed{};
bool                  reset_pending{};
bool                  homekit_read_confirmed{}, homekit_restored{};
uint64_t              trial_started{}, next_checkpoint{}, lease_since{};
uint64_t              last_button_sample{};
ButtonBootGate        button_gate;
ButtonState           button_state;
RollbackWatch         rollback_watch;
std::atomic<int>      disconnect_reason{};
std::atomic<uint32_t> station_stops{}, associations{}, leases{};
std::atomic<bool>     station_attempt_active{};
uint32_t              association_baseline{}, lease_baseline{}, stop_baseline{};
uint32_t              station_deferrals{};
uint64_t              stop_deadline{};
uint64_t              last_health_report{};
bool                  health_reported{};
bool                  waiting_for_stop{}, radio_failed{};
httpd_handle_t        server{};
char                  lan_token[33]{}; // home-network UI session, created once the station is up
const char*           operation = "idle";
uint64_t              now_ms() { return static_cast<uint64_t>(esp_timer_get_time()) / 1000; }

// The home-network UI manages HomeKit code rotation, unpairing and the optional Syslog target.
// Wi-Fi credentials never arrive over HTTP; Matter/BLE owns commissioning.
struct Request {
    uint32_t       sequence{};
    FormAction     action{};
    syslog::Config syslog_target;
    DoorCardName   door_name;
    char           token[33]{};
};
struct Result {
    uint32_t    sequence{};
    int         status  = 500;
    const char* message = "operation failed";
};
struct NetworkName {
    char     hostname[72]{};
    uint64_t retry_at{};
    uint32_t address{};
    bool     registered{}, delegated{};
};
NetworkName network_name;
void        refresh_mdns(uint64_t now, bool connected, uint32_t ipv4) {
    if (!connected || !ipv4) {
        if (network_name.delegated) {
            if (mdns_service_exists("_http", "_tcp", DEVICE_MDNS_LABEL))
                (void)mdns_service_remove_for_host(nullptr, "_http", "_tcp", DEVICE_MDNS_LABEL);
            (void)mdns_delegate_hostname_set_address(DEVICE_MDNS_LABEL, nullptr);
        }
        network_name = {};
        return;
    }
    if (now < network_name.retry_at) return;
    network_name.retry_at    = now + 1000;
    network_name.hostname[0] = 0;
    char label[MDNS_NAME_BUF_LEN]{};
    if (mdns_hostname_get(label) != ESP_OK) return;
    // CHIP may change the primary hostname. Keep an independent UI alias in the same responder.
    mdns_ip_addr_t address{};
    address.addr.type            = ESP_IPADDR_TYPE_V4;
    address.addr.u_addr.ip4.addr = ipv4;
    if (std::strcmp(label, DEVICE_MDNS_LABEL) == 0) {
        network_name.delegated = false; // The native profile already owns this primary name.
    } else if (!mdns_hostname_exists(DEVICE_MDNS_LABEL)) {
#if CONFIG_SUPRAMATIC_MATTER_SETUP
        if (!matter_setup::add_mdns_delegate_hostname(DEVICE_MDNS_LABEL, ipv4)) return;
#else
        if (mdns_delegate_hostname_add(DEVICE_MDNS_LABEL, &address) != ESP_OK) return;
#endif
        network_name.delegated = true;
    } else if (!network_name.registered || !network_name.delegated ||
               network_name.address != ipv4) {
        if (mdns_delegate_hostname_set_address(DEVICE_MDNS_LABEL, &address) != ESP_OK) return;
        network_name.delegated = true;
    }
    network_name.registered = true;
    network_name.address    = ipv4;
    std::strcpy(network_name.hostname, DEVICE_MDNS_NAME);
    if (!mdns_service_exists("_http", "_tcp", DEVICE_MDNS_LABEL))
        (void)mdns_service_add_for_host(nullptr, "_http", "_tcp", DEVICE_MDNS_LABEL, 80, nullptr,
                                        0);
}
struct View {
    supramatic::network::Snapshot network;
    bool               connected{}, pending{}, fault{}, hap_ready{}, responder{}, bus_seen{};
    bool               wifi_saved{}, homekit_confirmed{}, homekit_restored{};
    bool               matter_commissioned{}, matter_window_open{};
    unsigned           paired{}, matter_fabrics{};
    uint64_t           uptime{};
    uint32_t           free_internal{}, largest_internal{};
    char               lan_token[33]{}, code[9]{}, setup_id[5]{}, ip[16]{};
    char               homekit_serial[18]{}, hostname[72]{};
    DoorCardName       door_name;
    const char*        operation    = "idle";
    const char*        matter       = "disabled";
    const char*        matter_fault = "none";
    uint32_t           matter_fault_code{};
    const char*        door_state    = "unknown";
    int16_t            door_position = -1;
    bool               door_light_valid{};
    bool               door_light_on{};
    LightControlStatus door_light_control{};
    supramatic::DoorControlStatus door_control{};
    DoorCommandReceipt            door_receipt{};
    bool                          door_error{}, door_error_valid{};
    uint64_t                      oldest_door_sample_ms = UINT64_MAX;
};
bool setup_network_ready(const View& view) {
    return view.connected && view.hap_ready && !view.fault && !view.pending && view.lan_token[0] &&
           std::strcmp(view.matter, "commissioning") != 0 &&
           std::strcmp(view.hostname, DEVICE_MDNS_NAME) == 0;
}
void announce_lan(const View& view) {
    static bool announced{};
    if (!setup_network_ready(view)) {
        announced = false;
        return;
    }
    if (!announced) {
        diagnostics::print("SETUP_LAN url=%s\n", DEVICE_UI_URL);
        announced = true;
    }
}
// Setup codes are physical-USB output only, never appended to LAN diagnostics.
void setup_usb_line(const char* line) { std::printf("%s\n", line); }
void announce_setup(const View& view) {
    static char     previous[192]{}, previous_code[9]{}, previous_id[5]{};
    static uint64_t next_report{};
    char            line[192]{};
    const bool      ready = setup_network_ready(view) && view.wifi_saved;
    std::snprintf(line, sizeof(line),
                  "SETUP_STATE matter=%s wifi=%u saved=%u paired=%u confirmed=%u restored=%u "
                  "ready=%u error=%u",
                  view.matter, static_cast<unsigned>(view.connected),
                  static_cast<unsigned>(view.wifi_saved), static_cast<unsigned>(view.paired != 0),
                  static_cast<unsigned>(view.homekit_confirmed),
                  static_cast<unsigned>(view.homekit_restored), static_cast<unsigned>(ready),
                  static_cast<unsigned>(view.fault));
    if (std::strcmp(line, previous) != 0 || view.uptime >= next_report) {
        setup_usb_line(line);
        std::strcpy(previous, line);
        next_report = view.uptime + 3000;
    }
    if (!ready || view.paired || !view.code[0]) {
        previous_code[0] = previous_id[0] = 0;
        return;
    }
    if (std::strcmp(previous_code, view.code) == 0 && std::strcmp(previous_id, view.setup_id) == 0)
        return;
    HapQR qr;
    std::snprintf(
        line, sizeof(line), "HOMEKIT_SETUP payload=%s code=%.3s-%.2s-%.3s",
        qr.get(static_cast<uint32_t>(std::strtoul(view.code, nullptr, 10)), view.setup_id, 4),
        view.code, view.code + 3, view.code + 5);
    setup_usb_line(line);
    std::memcpy(previous_code, view.code, sizeof(previous_code));
    std::memcpy(previous_id, view.setup_id, sizeof(previous_id));
}
StaticQueue_t request_storage, result_storage, view_storage;
uint8_t request_bytes[sizeof(Request)], result_bytes[sizeof(Result)], view_bytes[sizeof(View)];
QueueHandle_t requests{}, results{}, views{};

void random_hex(char* destination, size_t bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < bytes; ++i) {
        const auto random      = static_cast<uint8_t>(esp_random());
        destination[2 * i]     = digits[random >> 4];
        destination[2 * i + 1] = digits[random & 15];
    }
    destination[2 * bytes] = 0;
}
void random_code(char (&code)[9]) {
    do {
        for (unsigned i = 0; i < 8; ++i) code[i] = static_cast<char>('0' + esp_random() % 10);
        code[8] = 0;
    } while (!pairing_code_valid(code));
}
bool persist(Config next) {
    if (storage_fault) return false;
    if (config.generation == UINT32_MAX) {
        storage_fault = true;
        publish_control_fault(true);
        return false;
    }
    next.generation = config.generation + 1;
    seal(next);
    const auto result = save_config(next);
    if (result != ESP_OK) {
        storage_fault = true;
        publish_control_fault(true);
        ESP_LOGE("setup", "Configuration persistence failed; no erase/restart (%d)", result);
        return false;
    }
    config = next;
    return true;
}
const Credentials& desired() { return config.wifi_pending ? config.candidate : config.active; }
bool               connect_current() {
    if (matter_setup::owns_network()) return true;
    if (waiting_for_stop) return true; // Retries cannot bypass the stop barrier.
    const auto& credentials = desired();
    if (!credentials.ssid[0]) return true;
    // Do not rewrite STA config while its previous connect is still in flight.
    if (station_attempt_active.exchange(true)) return true;
    if (config.wifi_pending) {
        association_baseline = associations.load();
        lease_baseline       = leases.load();
        lease_since          = 0;
    }
    const bool result = wifi::begin(credentials.ssid, credentials.password);
    if (!result) {
        station_attempt_active.store(false);
        radio_failed = true;
        ESP_LOGE("setup", "Station begin failed (status=%d); previous credentials retained",
                               static_cast<int>(result));
        return false;
    }
    return true;
}
// The project owner schedules station recovery after the Matter handoff.
void scheduled_connect() { (void)connect_current(); }
bool reconnect() {
    const auto& credentials = desired();
    disconnect_reason.store(0);
    radio_failed = false;
    if ((wifi::mode() & WIFI_MODE_STA) == 0) {
        station_attempt_active.store(false);
        waiting_for_stop = false; // An inactive station has no old lease to drain.
        if (!credentials.ssid[0]) return true;
        if (!wifi::enable_station(true)) {
            radio_failed = true;
            return false;
        }
        return connect_current();
    }
    // A confirmed station STOP event drains old
    // association/IP events before this owner's next begin(), including same-SSID
    // password changes. An old still-valid IP can never promote new credentials.
    stop_baseline    = station_stops.load();
    waiting_for_stop = true;
    stop_deadline    = now_ms() + 2000;
    radio_failed     = false;
    if (!wifi::enable_station(false)) {
        waiting_for_stop = false;
        radio_failed     = true;
        return false;
    }
    return true;
}
void advance_station_restart(uint64_t now) {
    if (!waiting_for_stop) return;
    if (station_stops.load() > stop_baseline) {
        waiting_for_stop = false;
        station_attempt_active.store(false);
        // Never restart a station without credentials.
        if (desired().ssid[0] && (!wifi::enable_station(true) || !connect_current()))
            radio_failed = true;
    } else if (now >= stop_deadline) {
        waiting_for_stop = false;
        radio_failed     = true;
    }
}
// Five-second hold: erase Wi-Fi, the setup code and the HomeKit identity and pairings, then
// restart into first setup. The project store goes first and the HomeKit store after it, so a
// boot after a partial erase regenerates a code and verifier rather than mixing old and new.
// Nothing restarts after a failed erase: setup fails closed until a new hold retries.
bool erase_setup_storage() {
    auto erase_namespace = [](const char* name, bool require_empty_readback) -> bool {
        nvs_handle_t handle{};
        esp_err_t    result = nvs_open(name, NVS_READWRITE, &handle);
        if (result == ESP_OK) {
            result = nvs_erase_all(handle);
            if (result == ESP_OK) result = nvs_commit(handle);
            if (result == ESP_OK && require_empty_readback) {
                size_t used{};
                result = nvs_get_used_entry_count(handle, &used);
                if (result == ESP_OK && used != 0) result = ESP_ERR_INVALID_STATE;
            }
            nvs_close(handle);
        }
        if (result != ESP_OK) {
            diagnostics::print("SETUP_RESET namespace=%s error=%s\n", name,
                               esp_err_to_name(result));
            return false;
        }
        return true;
    };
    bool erased = erase_namespace("sm_setup", true);
    if (!matter_setup::erase()) erased = false;
    if (hap_backend::erase() != ESP_OK) erased = false;
    for (const char* name : {"SRP", "HAP", "CHAR", "WIFI", "OTA"}) {
        nvs_handle_t ro_handle{};
        esp_err_t    probe = nvs_open(name, NVS_READONLY, &ro_handle);
        if (probe == ESP_ERR_NVS_NOT_FOUND) continue;
        if (probe != ESP_OK) {
            diagnostics::print("SETUP_RESET namespace=%s error=%s\n", name, esp_err_to_name(probe));
            erased = false;
            continue;
        }
        size_t used{};
        probe = nvs_get_used_entry_count(ro_handle, &used);
        nvs_close(ro_handle);
        if (probe != ESP_OK) {
            diagnostics::print("SETUP_RESET namespace=%s error=%s\n", name, esp_err_to_name(probe));
            erased = false;
            continue;
        }
        if (used == 0) continue;
        if (!erase_namespace(name, true)) erased = false;
    }
    return erased;
}
void factory_reset() {
    inhibit_door_commands();
    // Defer the physical reset until the active flash or handoff transaction ends
    // and any active bus owner confirms inhibition and intent retirement.
    const ota::ManagementGuard management(true);
    if (!management || ota::busy() || !confirm_door_inhibit(reset_pending ? 0 : 200)) {
        reset_pending = true;
        return;
    }
    reset_pending = false;
    status_led::set_button(led::Override::Resetting);
    diagnostics::print("SETUP_RESET held=%us erasing=wifi,setup_code,homekit\n",
                       static_cast<unsigned>(RESET_HOLD_MS / 1000));
    if (!erase_setup_storage()) {
        storage_fault = true;
        publish_control_fault(true);
        operation = "reset_failed";
        status_led::set_button(led::Override::None); // the fault pattern takes over
        diagnostics::print("SETUP_RESET incomplete; not restarting, hold again to retry\n");
        return;
    }
    diagnostics::print("SETUP_RESET done; restarting into first setup\n");
    std::fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(1000)); // keep the reset light visible; the erase takes milliseconds
    esp_restart();
}
// Three seconds arm the reset warning; only five seconds change persisted setup state.
void handle_button(ButtonEvent event, bool) {
    switch (event) {
    case ButtonEvent::Setup:
        status_led::set_button(led::Override::ResetArmed);
        break;
    case ButtonEvent::Aborted:
        status_led::set_button(led::Override::None);
        break;
    case ButtonEvent::Reset:
        factory_reset();
        break;
    case ButtonEvent::None:
        break;
    }
}
void poll_button(uint64_t now) {
    if (now - last_button_sample < BUTTON_SAMPLE_MS) return;
    last_button_sample = now;
    const bool pressed = gpio_get_level(static_cast<gpio_num_t>(board::button_gpio)) == 0;
    if (!button_boot_gate_open(button_gate, pressed)) return;
    handle_button(button_update(button_state, pressed, now), true);
}
bool configure_button() {
    gpio_config_t button{};
    button.pin_bit_mask = 1ULL << board::button_gpio;
    button.mode         = GPIO_MODE_INPUT;
    button.pull_up_en   = GPIO_PULLUP_ENABLE;
    return gpio_config(&button) == ESP_OK;
}
void set_door_feedback(View& view, const GarageObservation& observation, uint64_t now_us) {
    const auto& garage = observation.garage;
    view.responder     = observation.responder_ready;
    view.bus_seen      = bus_contact_fresh(observation, now_us);
    uint64_t oldest_us = garage.last_bus_us;
    // A bus poll updates contact without updating any motor values. Age the response from
    // the oldest field actually published, falling back to contact alone for a silent drive.
    const auto fresh = [&](bool valid, uint64_t sampled_us) {
        if (!view.bus_seen || !observation_fresh(valid, sampled_us, now_us, bus_max_age_us))
            return false;
        oldest_us = std::min(oldest_us, sampled_us);
        return true;
    };
    view.door_state = fresh(garage.state_valid, garage.last_state_us)
                          ? diagnostics::door_name(garage.state)
                          : "unknown";
    view.door_position =
        fresh(garage.position_valid, garage.last_position_us) ? garage.position_200 : -1;
    view.door_light_valid = fresh(garage.light_valid, garage.last_light_us);
    view.door_error_valid = fresh(garage.actuator_error_valid, garage.last_error_us);
    view.door_light_on    = garage.light_on;
    view.door_error       = garage.actuator_error;
    view.oldest_door_sample_ms =
        garage.bus_seen && now_us >= garage.last_bus_us ? oldest_us / 1000 : UINT64_MAX;
}
void publish_view() {
    diagnostics::sample_owner_stack();
    View view{};
    view.network   = network::snapshot();
    view.connected = wifi::connected();
    view.pending   = config.wifi_pending;
    view.fault     = storage_fault || http_failed || hap_backend::storage_fault.load() ||
                 std::strcmp(matter_setup::state(), "error") == 0;
    view.hap_ready = hap_backend::ready();
    view.paired    = hap_backend::paired();
    if (!view.paired) homekit_read_confirmed = homekit_restored = false;
    view.wifi_saved        = config.active.ssid[0] != 0 && !config.wifi_pending;
    view.homekit_confirmed = view.paired != 0 && homekit_read_confirmed;
    view.homekit_restored  = view.paired != 0 && homekit_restored;
    std::snprintf(view.homekit_serial, sizeof(view.homekit_serial), "%s", hap_backend::serial());
    view.uptime              = now_ms();
    view.operation           = operation;
    view.door_name           = door_name;
    view.matter              = matter_setup::state();
    view.matter_fault        = matter_setup::error_reason();
    view.matter_fault_code   = matter_setup::error_code();
    view.matter_commissioned = matter_setup::is_commissioned();
    view.matter_fabrics      = matter_setup::fabric_count();
    view.matter_window_open  = matter_setup::is_commissioning_open();
    auto       observation   = read_hcp_observation();
    const auto now_us        = static_cast<uint64_t>(esp_timer_get_time());
    set_door_feedback(view, observation, now_us);
    view.door_light_control = read_light_control_status();
    view.door_control       = observation.door_control;
    if (view.door_control.pending &&
        (!view.bus_seen || (view.door_control.has_position && view.door_position < 0) ||
         now_us >= view.door_control.expires_us))
        view.door_control.pending = false;
    view.door_receipt = observation.door_receipt;
    // The owner may have settled against a newer sample than this mailbox read.
    if (observation.garage.last_light_us < view.door_light_control.feedback_us)
        view.door_light_control.pending = true;
    view.free_internal    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    view.largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!ota::transfer_active())
        refresh_mdns(view.uptime, view.connected, static_cast<uint32_t>(wifi::address()));
    if (view.connected) {
        std::memcpy(view.hostname, network_name.hostname, sizeof(view.hostname));
        auto ip = wifi::address();
        std::snprintf(view.ip, sizeof(view.ip), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    }
    // The home-network UI session starts once the station is up, so the radio seeds esp_random().
    if (server && view.connected && !lan_token[0]) random_hex(lan_token, 16);
    if (server && view.connected) std::memcpy(view.lan_token, lan_token, sizeof(lan_token));
    // The setup code is offered only while no controller is paired.
    if (!view.fault && offer_setup_code(view.paired, config.pairing_pending)) {
        std::memcpy(view.code, config.code, sizeof(config.code));
        std::memcpy(view.setup_id, config.setup_id, sizeof(config.setup_id));
    }
    ota::publish_health({view.uptime, view.connected, view.hap_ready, view.fault, view.pending,
                         view.free_internal, view.largest_internal,
                         diagnostics::owner_stack_free()});
    (void)xQueueOverwrite(views, &view);
    announce_lan(view);
    announce_setup(view);
    led::Inputs leds;
    leds.started         = true;
    leds.fault           = view.fault;
    leds.setup_open      = std::strcmp(view.matter, "commissioning") == 0;
    leds.wifi_configured = desired().ssid[0] != 0;
    leds.wifi_testing    = view.pending;
    leds.wifi_connected  = view.connected;
    leds.hap_ready       = view.hap_ready;
    leds.paired          = view.paired != 0;
    leds.bus_seen        = view.bus_seen;
    status_led::publish(leds);
    if (!health_reported || view.uptime - last_health_report >= 30'000) {
        health_reported    = true;
        last_health_report = view.uptime;
        diagnostics::print("SETUP_HEALTH uptime_ms=%llu hap_ready=%d wifi=%d pending=%d "
                           "paired=%u storage_error=%d hcp_ready=%d heap=%u largest=%u "
                           "sta_deferred=%u operation=%s\n",
                           static_cast<unsigned long long>(view.uptime), view.hap_ready,
                           view.connected, view.pending, view.paired, view.fault, view.responder,
                           static_cast<unsigned>(view.free_internal),
                           static_cast<unsigned>(view.largest_internal),
                           static_cast<unsigned>(station_deferrals), view.operation);
    }
}
View snapshot() {
    View view{};
    if (views) (void)xQueuePeek(views, &view, 0);
    return view;
}

// A request from the home network, addressed to this device's station IP or actual mDNS name.
bool lan_ui(httpd_req_t* req, const View& view) {
    if (!view.connected || !view.lan_token[0]) return false;
    char       host[96]{};
    const auto host_size = httpd_req_get_hdr_value_len(req, "Host");
    return host_size != 0 && host_size < sizeof(host) &&
           httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK &&
           lan_host_allowed(std::string_view(host, host_size), view.ip, view.hostname);
}
// Origin is optional; when a browser sends one (including empty) it must name this device over
// plain HTTP.
bool request_origin_allowed(httpd_req_t* req, const View& view) {
    char       origin[128]{};
    const auto status = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
    if (status == ESP_ERR_NOT_FOUND) return true;
    if (status != ESP_OK) return false;
    return lan_origin_allowed(true, std::string_view(origin), view.ip, view.hostname);
}
esp_err_t reply(httpd_req_t* req, int status, const char* body) {
    const char* line = status == 200   ? "200 OK"
                       : status == 202 ? "202 Accepted"
                       : status == 400 ? "400 Bad Request"
                       : status == 403 ? "403 Forbidden"
                       : status == 404 ? "404 Not Found"
                       : status == 409 ? "409 Conflict"
                       : status == 413 ? "413 Payload Too Large"
                       : status == 415 ? "415 Unsupported Media Type"
                       : status == 502 ? "502 Bad Gateway"
                       : status == 504 ? "504 Gateway Timeout"
                                       : "503 Service Unavailable";
    httpd_resp_set_status(req, line);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    const auto sent = httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    return status >= 400 ? ESP_FAIL : sent; // close rejected bodies instead of unbounded IDF purge
}
esp_err_t error(httpd_req_t* req, int status, const char* message) {
    if (status == 503) httpd_resp_set_hdr(req, "Connection", "close");
    char body[192]{};
    std::snprintf(body, sizeof(body), "{\"ok\":false,\"message\":\"%s\"}", message);
    return reply(req, status, body);
}

// Pre-gzipped home-network UI; no setup AP, DNS redirect or captive page.
extern const uint8_t ui_start[] asm("_binary_ui_html_gz_start");
extern const uint8_t ui_end[] asm("_binary_ui_html_gz_end");
esp_err_t            send_page(httpd_req_t* req, const uint8_t* start, const uint8_t* end) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, reinterpret_cast<const char*>(start), end - start);
}
bool ota_authorized(const char* session) {
    const auto       view = snapshot();
    const LanSession live{view.connected, view.hap_ready, view.fault, view.pending, view.uptime};
    return ota_session_allowed(live, now_ms(), view.lan_token, session ? session : "");
}
esp_err_t send_pairing(httpd_req_t* req, const View& view) {
    char supplied[33]{};
    if (httpd_req_get_hdr_value_len(req, "X-Setup-Token") != 32 ||
        httpd_req_get_hdr_value_str(req, "X-Setup-Token", supplied, sizeof(supplied)) != ESP_OK ||
        !token_equal(view.lan_token, supplied))
        return error(req, 403, "Invalid session token");
    if (!view.hap_ready) return error(req, 503, "HomeKit storage is not ready");
    if (view.paired != 0 || !view.code[0]) return error(req, 409, "Already paired");
    HapQR qr;
    char  body[160]{};
    std::snprintf(
        body, sizeof(body), "{\"code\":\"%.3s-%.2s-%.3s\",\"payload\":\"%s\",\"paired\":%u}",
        view.code, view.code + 3, view.code + 5,
        qr.get(static_cast<uint32_t>(std::strtoul(view.code, nullptr, 10)), view.setup_id, 4),
        view.paired);
    return reply(req, 200, body);
}
esp_err_t send_matter_pairing(httpd_req_t* req, const View& view) {
    char supplied[33]{};
    if (httpd_req_get_hdr_value_len(req, "X-Setup-Token") != 32 ||
        httpd_req_get_hdr_value_str(req, "X-Setup-Token", supplied, sizeof(supplied)) != ESP_OK ||
        !token_equal(view.lan_token, supplied))
        return error(req, 403, "Invalid session token");
    if (view.matter_commissioned) return error(req, 409, "Already paired");
    if (!view.matter_window_open) return error(req, 409, "Commissioning window is closed");
    char qr[128]{}, manual[32]{};
    if (!matter_setup::get_pairing_codes(qr, sizeof(qr), manual, sizeof(manual)))
        return error(req, 503, "Matter codes unavailable");
    char body[256]{};
    std::snprintf(body, sizeof(body),
                  "{\"code\":\"%s\",\"payload\":\"%s\",\"commissioned\":false,\"window_open\":%s}",
                  manual, qr, view.matter_window_open ? "true" : "false");
    return reply(req, 200, body);
}
esp_err_t send_status(httpd_req_t* req, const View& view) {
    const auto now = now_ms();
    if (now < view.uptime || now - view.uptime > lan_session_max_age_ms)
        return error(req, 503, "Device status unavailable");
    char body[2304]{}, rssi[12]{};
    if (view.network.associated && view.network.channel)
        std::snprintf(rssi, sizeof(rssi), "%d", view.network.rssi);
    else
        std::strcpy(rssi, "null");
    // SSIDs are byte strings. Keep the LAN response valid even for non-UTF-8 names.
    char      ssid[6 * (sizeof(view.network.ssid) - 1) + 3]{};
    const int ssid_len = mcp::emit_json_string(ssid, sizeof(ssid), view.network.ssid);
    if (!view.connected || ssid_len < 0 || !json::json_syntax_valid(ssid, ssid_len))
        std::strcpy(ssid, "null");
    char name_json[2 * door_name_max_bytes + 3]{};
    if (mcp::emit_json_string(name_json, sizeof(name_json), view.door_name.data()) < 0)
        return error(req, 503, "Status response exceeds buffer");
    char door_pos[16]{}, door_target_pos[16]{}, door_light[16]{}, door_age[32]{},
        door_receipt[96] = "null";
    if (view.door_position >= 0)
        std::snprintf(door_pos, sizeof(door_pos), "%d", view.door_position);
    else
        std::strcpy(door_pos, "null");
    if (view.door_control.pending && view.door_control.has_position &&
        view.door_control.target_200 <= 200)
        std::snprintf(door_target_pos, sizeof(door_target_pos), "%u",
                      static_cast<unsigned>(view.door_control.target_200));
    else
        std::strcpy(door_target_pos, "null");
    if (view.door_light_valid)
        std::strcpy(door_light, view.door_light_on ? "true" : "false");
    else
        std::strcpy(door_light, "null");
    if (view.oldest_door_sample_ms != UINT64_MAX && now >= view.oldest_door_sample_ms)
        std::snprintf(door_age, sizeof(door_age), "%llu",
                      static_cast<unsigned long long>(now - view.oldest_door_sample_ms));
    else
        std::strcpy(door_age, "null");
    if (view.door_receipt.revision) {
        constexpr const char* states[] = {
            "unknown",         "planning", "staged",  "direction_observed",
            "target_observed", "expired",  "rejected"};
        const auto& receipt = view.door_receipt;
        const auto  state   = static_cast<unsigned>(receipt.state);
        const auto* command = receipt.command == DoorCommand::Open       ? "open"
                              : receipt.command == DoorCommand::Close    ? "close"
                              : receipt.command == DoorCommand::Position ? "position"
                                                                         : "stop";
        std::snprintf(door_receipt, sizeof(door_receipt),
                      "{\"revision\":%u,\"command\":\"%s\",\"state\":\"%s\"}",
                      static_cast<unsigned>(receipt.revision), command,
                      state < std::size(states) ? states[state] : "unknown");
    }
    const int count = std::snprintf(
        body, sizeof(body),
        "{\"connected\":%s,\"pending\":%s,\"storage_error\":%s,\"hap_ready\":%s,"
        "\"paired_controllers\":%u,\"homekit_authenticated\":%s,\"homekit_serial\":\"%.17s\","
        "\"ip\":\"%s\",\"operation\":\"%s\",\"uptime_ms\":%llu,"
        "\"hcp_ready\":%s,\"bus_seen\":%s,\"heap_internal\":%u,\"largest_internal\":%u,"
        "\"version\":\"%.31s\",\"board\":\"%s\",\"setup_button\":\"%s\",\"hostname\":\"%s\","
#ifdef SUPRAMATIC_STABLE_OTA
        "\"stable_ota\":true,"
#endif
        "\"matter\":\"%s\",\"matter_commissioned\":%s,\"matter_window_open\":%s,"
        "\"matter_fabrics\":%u,\"matter_fault\":\"%s\",\"matter_fault_code\":%u,"
        "\"door_name\":%s,\"door\":{\"state\":\"%s\",\"position_200\":%s,"
        "\"target_position_200\":%s,\"light\":%s,"
        "\"light_pending\":%s,\"light_target\":%s,\"light_revision\":\"%llu\",\"error\":%s,\"age_"
        "ms\":%s,\"command_receipt\":%s},"
        "\"network\":{\"associated\":%s,\"rssi\":%s,\"channel\":%u,\"ssid\":%s,\"standard\":\"%s\","
        "\"reconnects\":%u,\"lease_losses\":%u,\"last_disconnect_reason\":%d,"
        "\"dhcp_restarts\":%u,\"recovery_requests\":%u,\"recovery_failures\":%u,"
        "\"gateway_verified\":%s,\"gateway_probe\":\"%s\",\"probe_uptime_ms\":%llu,"
        "\"recovery_reason\":\"%s\"}}",
        view.connected ? "true" : "false", view.pending ? "true" : "false",
        view.fault ? "true" : "false", view.hap_ready ? "true" : "false", view.paired,
        view.homekit_confirmed ? "true" : "false", view.homekit_serial, view.ip, view.operation,
        static_cast<unsigned long long>(view.uptime), view.responder ? "true" : "false",
        view.bus_seen ? "true" : "false", static_cast<unsigned>(view.free_internal),
        static_cast<unsigned>(view.largest_internal), esp_app_get_description()->version,
        board::name, board::setup_button, view.hostname, view.matter,
        view.matter_commissioned ? "true" : "false", view.matter_window_open ? "true" : "false",
        view.matter_fabrics, view.matter_fault, static_cast<unsigned>(view.matter_fault_code),
        name_json, view.door_state, door_pos, door_target_pos, door_light,
        view.door_light_control.pending ? "true" : "false",
        view.door_light_control.pending ? (view.door_light_control.target ? "true" : "false")
                                        : "null",
        static_cast<unsigned long long>(view.door_light_control.revision),
        view.door_error_valid ? (view.door_error ? "true" : "false") : "null", door_age,
        door_receipt, view.network.associated ? "true" : "false", rssi,
        static_cast<unsigned>(view.network.channel), ssid,
        view.connected && view.network.wifi_standard ? view.network.wifi_standard : "",
        static_cast<unsigned>(view.network.reconnects),
        static_cast<unsigned>(view.network.lease_losses), view.network.last_disconnect_reason,
        static_cast<unsigned>(view.network.dhcp_restarts),
        static_cast<unsigned>(view.network.recovery_requests),
        static_cast<unsigned>(view.network.recovery_failures),
        view.network.gateway_verified ? "true" : "false", network::probe_name(view.network.probe),
        static_cast<unsigned long long>(view.network.probe_at_ms),
        network::reason_name(view.network.recovery));
    if (count < 0 || static_cast<size_t>(count) >= sizeof(body))
        return error(req, 503, "Status response exceeds buffer");
    return reply(req, 200, body);
}
esp_err_t verify_syslog_save_target(httpd_req_t* req, const View& view,
                                    const syslog::Config& target) {
    if (!target.server[0]) return ESP_OK;
    if (ota::transfer_active()) return error(req, 409, "Firmware update in progress");
    if (!view.connected) {
        return error(req, syslog::syslog_save_probe_http_status(syslog::ProbeReason::NoWifi),
                     syslog::syslog_save_probe_http_message(syslog::ProbeReason::NoWifi));
    }
    const auto probe = syslog::verify_target(target, [] { return ota::transfer_active(); });
    if (probe.cancelled || ota::transfer_active())
        return error(req, 409, "Firmware update in progress");
    if (probe.reason != syslog::ProbeReason::Ok) {
        return error(req, syslog::syslog_save_probe_http_status(probe.reason),
                     syslog::syslog_save_probe_http_message(probe.reason));
    }
    return ESP_OK;
}
esp_err_t handle(httpd_req_t* req) {
    const monitoring::HttpOperation deadline(req->method == HTTP_POST &&
                                             std::strcmp(req->uri, "/ota") == 0);
    try {
        const auto view = snapshot();
        if (!lan_ui(req, view)) return error(req, 403, "Home-network access required");
        const bool is_post = req->method == HTTP_POST;
        if (ota::transfer_active() && !ota::http_route_allowed_during_transfer(req->uri, is_post))
            return error(req, 503, "Firmware update in progress");
        if (!ota::http_route_exempt_from_heap_shedding(req->uri, is_post) &&
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) <
                ota::http_min_largest_block_bytes)
            return error(req, 503, "Heap low; retry shortly");
        if (req->method == HTTP_GET) {
            if (req->content_len) return error(req, 400, "GET requires an empty body");
            if (std::strcmp(req->uri, "/status") == 0) return send_status(req, view);
            if (std::strcmp(req->uri, "/") == 0) return send_page(req, ui_start, ui_end);
            if (std::strcmp(req->uri, "/ota/status") == 0) return ota::send_status(req);
#ifdef SUPRAMATIC_STABLE_OTA
            if (std::strcmp(req->uri, "/ota/stable/status") == 0) return ota::release::status(req);
#endif
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
            if (std::strcmp(req->uri, "/debug/ulp/migration") == 0) {
                char      body[768]{};
                const int n = ulp_migration::status_json(body, sizeof(body));
                if (n < 0 || static_cast<size_t>(n) >= sizeof(body))
                    return error(req, 503, "Kernel status exceeds buffer");
                return reply(req, 200, body);
            }
#endif
#ifdef SUPRAMATIC_HCP_ULP
            if (std::strcmp(req->uri, "/debug/ulp") == 0) {
#ifdef SUPRAMATIC_STABLE_OTA
                // Bind the replacement token and the retained restart receipt to this response.
                return ota::send_ulp_restart_status(
                    req, ota_authorized(view.lan_token) ? view.lan_token : nullptr);
#else
                return ota::send_ulp_restart_status(req);
#endif
            }
            if (std::strcmp(req->uri, "/debug/ulp/flash") == 0)
                return ota::send_ulp_flash_status(req);
#endif
            if (std::strcmp(req->uri, "/mcp") == 0) return mcp::handle_get(req);
            if (std::strcmp(req->uri, "/syslog") == 0) {
                syslog::Snapshot report;
                if (!syslog::snapshot(report)) return error(req, 503, "Syslog status busy");
                char      body[448]{};
                const int length = std::snprintf(
                    body, sizeof(body),
                    "{\"server\":\"%s\",\"port\":%u,\"state\":\"%s\",\"reachable\":%s,"
                    "\"probe_reason\":\"%s\",\"probe_error\":%d,"
                    "\"sent\":%u,\"dropped\":%u,\"error\":%d,\"storage_error\":%s,"
                    "\"hcp_diagnostics\":%s}",
                    report.config.server, static_cast<unsigned>(report.config.port), report.state,
                    report.reachable ? "true" : "false",
                    syslog::syslog_probe_reason_name(report.probe_reason), report.probe_error,
                    static_cast<unsigned>(report.sent), static_cast<unsigned>(report.dropped),
                    report.error, report.storage_error ? "true" : "false",
                    report.config.server[0] && !report.storage_error ? "true" : "false");
                if (length < 0 || static_cast<size_t>(length) >= sizeof(body))
                    return error(req, 503, "Syslog status unavailable");
                return reply(req, 200, body);
            }
            if (view.fault)
                return error(req, 503, "Storage unavailable; no configuration was erased");
            if (std::strcmp(req->uri, "/session") == 0) {
                char body[80]{};
                std::snprintf(body, sizeof(body), "{\"token\":\"%s\"}", view.lan_token);
                httpd_resp_set_hdr(req, "Connection", "close");
                return reply(req, 200, body);
            }
            if (std::strcmp(req->uri, "/pairing") == 0) return send_pairing(req, view);
            if (std::strcmp(req->uri, "/matter/pairing") == 0)
                return send_matter_pairing(req, view);
            return error(req, 404, "Not found");
        }
        if (req->method != HTTP_POST) return error(req, 405, "Method not allowed");
        if (view.fault) return error(req, 503, "Storage unavailable");
        if (!request_origin_allowed(req, view))
            return error(req, 403, "Cross-origin request rejected");
        // MCP exposes door state, diagnostics, the syslog target and OTA state. It is a
        // management surface like /ota: same origin, storage and session-token guards.
        if (std::strcmp(req->uri, "/mcp") == 0) {
            char supplied[33]{};
            if (httpd_req_get_hdr_value_len(req, "X-Setup-Token") != 32 ||
                httpd_req_get_hdr_value_str(req, "X-Setup-Token", supplied, sizeof(supplied)) !=
                    ESP_OK ||
                !token_equal(view.lan_token, supplied))
                return error(req, 403, "Invalid session token");
            return mcp::handle_post(req);
        }
        if (std::strcmp(req->uri, "/ota") == 0 || std::strcmp(req->uri, "/ota/pause-probe") == 0
#ifdef SUPRAMATIC_STABLE_OTA
            || std::strcmp(req->uri, "/ota/stable/check") == 0 ||
            std::strcmp(req->uri, "/ota/stable/install") == 0
#endif
#ifdef SUPRAMATIC_HCP_ULP
            || std::strcmp(req->uri, "/ota/recover") == 0 ||
            std::strcmp(req->uri, "/debug/ulp/restart") == 0 ||
            std::strcmp(req->uri, "/debug/ulp/flash") == 0
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
            || std::strcmp(req->uri, "/debug/ulp/migration") == 0
#endif
#endif
        ) {
            char supplied[33]{};
            if (httpd_req_get_hdr_value_len(req, "X-Setup-Token") != 32 ||
                httpd_req_get_hdr_value_str(req, "X-Setup-Token", supplied, sizeof(supplied)) !=
                    ESP_OK)
                return error(req, 403, "Invalid session token");
#ifdef SUPRAMATIC_STABLE_OTA
            if (std::strcmp(req->uri, "/ota/stable/check") == 0)
                return ota::release::check(req, supplied, ota_authorized);
            if (std::strcmp(req->uri, "/ota/stable/install") == 0)
                return ota::release::install(req, supplied, ota_authorized);
#endif
#ifdef SUPRAMATIC_HCP_ULP
            if (std::strcmp(req->uri, "/ota/recover") == 0)
                return ota::recover_boot_selection(req, supplied, ota_authorized);
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
            if (std::strcmp(req->uri, "/debug/ulp/migration") == 0)
                return ulp_migration::probe(req, supplied, ota_authorized);
#endif
            if (std::strcmp(req->uri, "/debug/ulp/restart") == 0)
                return ota::probe_ulp_restart(req, supplied, ota_authorized);
            if (std::strcmp(req->uri, "/debug/ulp/flash") == 0)
                return ota::probe_ulp_flash(req, supplied, ota_authorized);
#endif
            return std::strcmp(req->uri, "/ota/pause-probe") == 0
                       ? ota::probe_hcp_pause(req, supplied, ota_authorized)
                       : ota::upload(req, supplied, ota_authorized);
        }
        if (std::strcmp(req->uri, "/motion") == 0) {
            char       type[64]{};
            const auto type_len = httpd_req_get_hdr_value_len(req, "Content-Type");
            if (type_len >= sizeof(type) ||
                httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
                !setup::form_content_type(type))
                return error(req, 415, "Expected URL-encoded form");
            if (req->content_len == 0 || req->content_len > FORM_BODY_MAX)
                return error(req, 413, "Invalid body length");
            char       form_buf[FORM_BODY_MAX + 1]{};
            const auto started = now_ms();
            const auto got     = http_body_read(
                form_buf, sizeof(form_buf), req->content_len,
                [&](char* output, size_t bytes) {
                    const int count = httpd_req_recv(req, output, bytes);
                    return BodyChunk{count == HTTPD_SOCK_ERR_TIMEOUT ? BodyRecv::Timeout
                                         : count > 0                     ? BodyRecv::Data
                                                                         : BodyRecv::Error,
                                     count > 0 ? static_cast<size_t>(count) : 0};
                },
                [&] { return deadline.expired() || now_ms() - started >= 3000; });
            setup::MotionForm motion_form{};
            if (got <= 0 || !setup::parse_motion_form(
                                std::string_view(form_buf, static_cast<size_t>(got)), motion_form))
                return error(req, 400, "Invalid form");
            char       supplied[33]{};
            const auto hdr_len = httpd_req_get_hdr_value_len(req, "X-Setup-Token");
            if (hdr_len > 0 && (hdr_len != 32 ||
                                httpd_req_get_hdr_value_str(req, "X-Setup-Token", supplied,
                                                            sizeof(supplied)) != ESP_OK ||
                                !token_equal(view.lan_token, supplied)))
                return error(req, 403, "Invalid session token");
            if (motion_form.has(setup::MotionField::Token) &&
                !token_equal(view.lan_token, motion_form.token))
                return error(req, 403, "Invalid session token");
            if (hdr_len == 0 && !motion_form.has(setup::MotionField::Token))
                return error(req, 403, "Invalid session token");
            if (!motion_form.has(setup::MotionField::Command))
                return error(req, 400, "Unknown command");
            const std::string_view cmd_view(motion_form.command);
            if (cmd_view == "position") {
                uint8_t pct = 0;
                if (!motion_form.has(setup::MotionField::Position) ||
                    !setup::parse_position_percent(motion_form.position, pct))
                    return error(req, 400, "Invalid position");
                uint32_t revision{};
                if (!submit_door_position(static_cast<uint8_t>(pct * 2U), &revision))
                    return error(req, 409, "Command rejected");
                char body[64]{};
                std::snprintf(body, sizeof(body), "{\"ok\":true,\"door_revision\":%u}",
                              static_cast<unsigned>(revision));
                return reply(req, 200, body);
            }
            const auto door_command = cmd_view == "open"    ? DoorCommand::Open
                                      : cmd_view == "close" ? DoorCommand::Close
                                      : cmd_view == "stop"  ? DoorCommand::Stop
                                                            : DoorCommand::None;
            if (door_command != DoorCommand::None) {
                if (motion_form.has(setup::MotionField::Position))
                    return error(req, 400, "Unexpected fields");
                uint32_t revision{};
                if (!submit_door_command(door_command, &revision))
                    return error(req, 409, "Command rejected");
                char body[64]{};
                std::snprintf(body, sizeof(body), "{\"ok\":true,\"door_revision\":%u}",
                              static_cast<unsigned>(revision));
                return reply(req, 200, body);
            }
            if (cmd_view == "light" || cmd_view == "light_on" || cmd_view == "light_off") {
                if (motion_form.has(setup::MotionField::Position))
                    return error(req, 400, "Unexpected fields");
                uint64_t   revision{};
                const bool accepted =
                    cmd_view == "light"
                        ? toggle_light_command(&revision)
                        : submit_light_command(cmd_view == "light_on", 0, &revision);
                if (!accepted) return error(req, 409, "Command rejected");
                char body[96]{};
                std::snprintf(body, sizeof(body), "{\"ok\":true,\"light_revision\":\"%llu\"}",
                              static_cast<unsigned long long>(revision));
                return reply(req, 200, body);
            }
            return error(req, 400, "Unknown command");
        }
        const bool unpair        = std::strcmp(req->uri, "/unpair") == 0;
        const bool logging       = std::strcmp(req->uri, "/syslog") == 0;
        const bool naming        = std::strcmp(req->uri, "/door-name") == 0;
        const bool matter_unpair = std::strcmp(req->uri, "/matter/unpair") == 0;
        const bool matter_open   = std::strcmp(req->uri, "/matter/open") == 0;
        if (!unpair && !logging && !naming && !matter_unpair && !matter_open &&
            std::strcmp(req->uri, "/pairing-code") != 0)
            return error(req, 404, "Not found");
        const FormAction action = naming          ? FormAction::DoorName
                                  : logging       ? FormAction::Syslog
                                  : unpair        ? FormAction::Unpair
                                  : matter_unpair ? FormAction::MatterUnpair
                                  : matter_open   ? FormAction::MatterOpen
                                                  : FormAction::Rotate;
        char             type[64]{};
        const auto       type_length = httpd_req_get_hdr_value_len(req, "Content-Type");
        if (type_length >= sizeof(type) ||
            httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
            !setup::form_content_type(type))
            return error(req, 415, "Expected URL-encoded form");
        if (req->content_len == 0 || req->content_len > FORM_BODY_MAX)
            return error(req, 413, "Invalid body length");
        char       body[FORM_BODY_MAX + 1]{};
        const auto started = now_ms();
        const auto got     = http_body_read(
            body, sizeof(body), req->content_len,
            [&](char* output, size_t bytes) {
                const int count = httpd_req_recv(req, output, bytes);
                return BodyChunk{count == HTTPD_SOCK_ERR_TIMEOUT ? BodyRecv::Timeout
                                     : count > 0                     ? BodyRecv::Data
                                                                     : BodyRecv::Error,
                                 count > 0 ? static_cast<size_t>(count) : 0};
            },
            [&] { return deadline.expired() || now_ms() - started >= 3000; });
        Form form{};
        if (got < 0 || !parse_form(std::string_view(body, static_cast<size_t>(got)), form))
            return error(req, 400, naming ? "Invalid garage card name" : "Invalid form");
        if (!form.has(Field::Token) || !token_equal(view.lan_token, form.token))
            return error(req, 403, "Invalid session token");
        if (!form.has(Field::Confirm) || std::strcmp(form.confirm, form_confirmation(action)) != 0)
            return error(req, 400, "Explicit confirmation required");
        if (!form_action_valid(action, form)) return error(req, 400, "Unexpected fields");
        Request         request{};
        static uint32_t sequence{};
        request.sequence = ++sequence;
        request.action   = action;
        std::memcpy(request.token, form.token, sizeof(request.token));
        request.door_name = form.name;
        if (logging) {
            if (!syslog::parse_config(form.server, form.port, request.syslog_target))
                return error(req, 400, "Expected IPv4 or hostname and UDP port 1-65535");
            const esp_err_t verify = verify_syslog_save_target(req, view, request.syslog_target);
            if (verify != ESP_OK) return verify;
        }

        if (xQueueSend(requests, &request, 0) != pdTRUE) return error(req, 503, "Management busy");
        const auto wait_started = now_ms();
        Result     result{};
        do {
            if (xQueueReceive(results, &result, pdMS_TO_TICKS(100)) == pdTRUE &&
                result.sequence == request.sequence) {
                if (result.status >= 400) return error(req, result.status, result.message);
                return reply(req, result.status, "{\"ok\":true}");
            }
        } while (now_ms() - wait_started < 6000);
        return error(req, 504, "Outcome unknown; refresh status before retrying");
    } catch (const std::bad_alloc&) {
        return error(req, 503, "Out of memory");
    } catch (...) {
        return error(req, 503, "Request failed");
    }
}
Result execute(const Request& request) {
    // The home-network UI never interrupts an upload or a pending probation image.
    const ota::ManagementGuard management(true);
    if (!management) return {request.sequence, 409, "Firmware update in progress"};
    if (storage_fault || hap_backend::storage_fault.load())
        return {request.sequence, 503, "Storage unavailable"};
    // Every management request comes from the home-network UI and carries its session token.
    if (!token_equal(lan_token, request.token))
        return {request.sequence, 403, "Home-network session expired"};
    if (!hap_backend::ready()) return {request.sequence, 503, "HomeKit is not ready"};
    if (request.action == FormAction::DoorName) {
        if (!door_name_loaded || request.door_name != door_name) {
            if (save_door_name(request.door_name) != ESP_OK) {
                door_name_loaded = load_door_name(door_name) == ESP_OK;
                return {request.sequence, 503,
                        "Garage card name persistence failed; refresh status"};
            }
            door_name        = request.door_name;
            door_name_loaded = true;
        }
        return {request.sequence, 200, "Garage card name saved"};
    }
    if (request.action == FormAction::Syslog) {
        if (!syslog::valid_config(request.syslog_target))
            return {request.sequence, 400, "Invalid Syslog target"};
        if (!syslog::configure(request.syslog_target))
            return {request.sequence, 503, "Syslog persistence failed; refresh status"};
        diagnostics::print("SYSLOG state=%s\n",
                           request.syslog_target.server[0] ? "enabled" : "disabled");
        return {request.sequence, 200, "Syslog settings saved"};
    }
    if (request.action == FormAction::Unpair) {
        if (hap_backend::paired() == 0) return {request.sequence, 409, "Not paired"};
        if (hap_backend::unpair() != ESP_OK) {
            storage_fault = true;
            publish_control_fault(true);
            return {request.sequence, 503, "Unpair persistence failed"};
        }
        operation = "unpaired";
        return {request.sequence, 200, "Unpaired"};
    }
    if (request.action == FormAction::MatterUnpair) {
        if (!matter_setup::is_commissioned()) return {request.sequence, 409, "Not paired"};
        if (!matter_setup::unpair()) return {request.sequence, 503, "Matter unpair failed"};
        operation = "matter_unpaired";
        return {request.sequence, 200, "Matter unpaired"};
    }
    if (request.action == FormAction::MatterOpen) {
        if (matter_setup::is_commissioned()) return {request.sequence, 409, "Already paired"};
        if (!matter_setup::open_commissioning())
            return {request.sequence, 503, "Matter open failed"};
        operation = "matter_open";
        return {request.sequence, 200, "Matter commissioning window opened"};
    }
    if (!offer_setup_code(hap_backend::paired(), config.pairing_pending))
        return {request.sequence, 409, "Already paired"};
    Config next = config;
    random_code(next.code);
    next.pairing_pending = 1;
    if (!persist(next)) return {request.sequence, 503, "Code could not be stored"};
    if (hap_backend::set_code(config.code) != ESP_OK) {
        storage_fault = true;
        publish_control_fault(true);
        return {request.sequence, 503, "Verifier persistence failed"};
    }
    next                 = config;
    next.pairing_pending = 0;
    if (!persist(next)) return {request.sequence, 503, "Code activation could not be stored"};
    operation = "code_rotated";
    return {request.sequence, 200, "Code rotated"};
}

// The HTTP task reserves 14 KiB before request buffers. Keep that memory available to
// BLE/PASE/CASE until the SDK confirms BLE memory reclamation; native starts normally.
bool start_http_server() {
    if (server) return true;
    constexpr auto caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    if (heap_caps_get_largest_free_block(caps) < 20000 || heap_caps_get_free_size(caps) < 32000)
        return false;
    httpd_config_t options   = HTTPD_DEFAULT_CONFIG();
    options.stack_size       = 14336; // measured RSA/streaming peak was 9988 bytes on the same SDK
    options.max_uri_handlers = 23;
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    options.max_uri_handlers = 26;
#elif defined(SUPRAMATIC_STABLE_OTA)
    options.max_uri_handlers = 27;
#elif defined(SUPRAMATIC_HCP_ULP)
    options.max_uri_handlers = 24;
#endif
    options.lru_purge_enable  = true;
    options.recv_wait_timeout = 1; // keeps the three-second form-body deadline
    options.send_wait_timeout = 5;
    options.uri_match_fn      = httpd_uri_match_wildcard;
    options.core_id           = 0;
    // Keep the previous HAP socket headroom alongside browser and OTA requests.
    options.max_open_sockets = 7;
    diagnostics::trace_memory("before_http");
    const auto start_result = httpd_start(&server, &options);
    diagnostics::trace_memory(start_result == ESP_OK ? "after_http" : "http_failed");
    if (start_result != ESP_OK) {
        diagnostics::print(
            "SETUP_HTTP stage=start error=%s heap=%u largest=%u\n", esp_err_to_name(start_result),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
            static_cast<unsigned>(
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
        return false;
    }
    for (const char* uri : {"/", "/status", "/session", "/pairing", "/matter/pairing",
                            "/ota/status", "/syslog", "/mcp"
#ifdef SUPRAMATIC_STABLE_OTA
                            ,
                            "/ota/stable/status"
#endif
#ifdef SUPRAMATIC_HCP_ULP
                            ,
                            "/debug/ulp", "/debug/ulp/flash"
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
                            ,
                            "/debug/ulp/migration"
#endif
#endif
         }) {
        httpd_uri_t route{};
        route.uri     = uri;
        route.method  = HTTP_GET;
        route.handler = handle;
        if (httpd_register_uri_handler(server, &route) != ESP_OK) {
            httpd_stop(server);
            server = nullptr;
            return false;
        }
    }
    for (const char* uri : {"/pairing-code", "/unpair", "/matter/unpair", "/matter/open", "/ota",
                            "/syslog", "/mcp", "/motion", "/ota/pause-probe", "/door-name"
#ifdef SUPRAMATIC_STABLE_OTA
                            ,
                            "/ota/stable/check", "/ota/stable/install"
#endif
#ifdef SUPRAMATIC_HCP_ULP
                            ,
                            "/debug/ulp/restart", "/debug/ulp/flash", "/ota/recover"
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
                            ,
                            "/debug/ulp/migration"
#endif
#endif
         }) {
        httpd_uri_t route{};
        route.uri     = uri;
        route.method  = HTTP_POST;
        route.handler = handle;
        if (httpd_register_uri_handler(server, &route) != ESP_OK) {
            httpd_stop(server);
            server = nullptr;
            return false;
        }
    }
    return true;
}
bool ensure_http_server() {
    static uint64_t retry_at{};
    static uint32_t backoff_ms = 1000;
    if (server) return true;
    const auto now = now_ms();
    if (now < retry_at) return true;
    if (!matter_setup::http_start_ready()) return true;
    if (!start_http_server()) {
        http_failed = true;
        retry_at    = now + backoff_ms;
        if (backoff_ms < 30000) backoff_ms = std::min<uint32_t>(30000, backoff_ms * 2);
        diagnostics::print("SETUP_HTTP state=failed; retry scheduled, HCP continues\n");
        return true;
    }
    http_failed = false;
    retry_at    = 0;
    backoff_ms  = 1000;
    diagnostics::print("SETUP_HTTP state=ready\n");
    return true;
}
void poll_matter_management() {
    if (matter_setup::recovery_restart_required()) {
        if (confirm_door_inhibit(0)) {
            diagnostics::print("MATTER_EVENT incomplete_handoff_restarting; reopening BLE setup\n");
            std::fflush(stdout);
            esp_restart();
        }
        return;
    }
    Credentials matter_credentials{};
    if (!storage_fault && matter_setup::take_credentials(matter_credentials)) {
        Config next       = config;
        next.active       = matter_credentials;
        next.candidate    = {};
        next.wifi_pending = 0;
        const bool saved  = !config.wifi_pending && std::memcmp(&config.active, &matter_credentials,
                                                                sizeof(matter_credentials)) == 0;
        if (saved || persist(next)) {
            matter_setup::credentials_saved();
            operation = "matter_wifi_saved";
        } else {
            storage_fault = true;
            publish_control_fault(true);
        }
        for (volatile char& ch : matter_credentials.ssid) ch = 0;
        for (volatile char& ch : matter_credentials.password) ch = 0;
        for (volatile char& ch : next.active.ssid) ch = 0;
        for (volatile char& ch : next.active.password) ch = 0;
    }
    matter_setup::poll(!storage_fault && !http_failed && !hap_backend::storage_fault.load());
}
} // namespace

bool initialize() {
    bool missing{};
    if (load_config(config, missing) != ESP_OK) return false;
    syslog::initialize(); // Optional; a bad Syslog key never erases or blocks HomeKit storage.
    const auto name_result = load_door_name(door_name);
    door_name_loaded       = name_result == ESP_OK;
    if (!door_name_loaded)
        diagnostics::print("SETUP_CARD_NAME state=unavailable error=%s\n",
                           esp_err_to_name(name_result));
    diagnostics::trace_memory("config_loaded");
    if (missing) {
        config = {};
        random_code(config.code);
        constexpr char alphabet[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
        for (unsigned i = 0; i < 4; ++i) config.setup_id[i] = alphabet[esp_random() % 36];
        config.setup_id[4] = 0;
        seal(config);
        if (save_config(config) != ESP_OK) return false;
    }
    if (!wifi::initialize() || hap_backend::configure(config.code, config.setup_id) != ESP_OK)
        return false;
    diagnostics::trace_memory("network_ready");
    if (config.pairing_pending) {
        Config next          = config;
        next.pairing_pending = 0;
        if (!persist(next)) return false;
    }
    auto event = [](void*, esp_event_base_t base, int32_t id, void* data) {
        if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
            disconnect_reason.store(0);
            associations.fetch_add(1);
        } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
            leases.fetch_add(1);
            monitoring::network_up(true);
        } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
            monitoring::network_up(false);
        } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_STOP) {
            station_attempt_active.store(false);
            station_stops.fetch_add(1);
            monitoring::network_up(false);
        } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
            station_attempt_active.store(false);
            disconnect_reason.store(static_cast<wifi_event_sta_disconnected_t*>(data)->reason);
            monitoring::network_up(false);
        }
    };
    if (esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event, nullptr) != ESP_OK ||
        esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, event, nullptr) != ESP_OK)
        return false;
    return true;
}
bool start() {
    requests = xQueueCreateStatic(1, sizeof(Request), request_bytes, &request_storage);
    results  = xQueueCreateStatic(1, sizeof(Result), result_bytes, &result_storage);
    views    = xQueueCreateStatic(1, sizeof(View), view_bytes, &view_storage);
    if (!requests || !results || !views) return false;
    diagnostics::print("SETUP_HARDWARE board=%s button=%s button_gpio=%d uart_rx=%d uart_tx=%d\n",
                       board::name, board::setup_button, board::button_gpio, board::rx_gpio,
                       board::tx_gpio);
    if (!configure_button()) return false;
    initialized      = true;
    homekit_restored = hap_backend::paired() != 0;
    trial_started    = now_ms();
    next_checkpoint  = trial_started + 30'000;
    diagnostics::trace_memory("before_matter");
    if (!matter_setup::start(config.active.ssid[0] != 0)) return false;
    diagnostics::trace_memory("after_matter");
    // BLE commissioning needs modem sleep for radio coexistence. Native HAP prefers low latency.
    if (!wifi::set_sleep(matter_setup::owns_network()))
        ESP_LOGW("setup", "Could not apply WiFi/BLE power policy");
    if (!ensure_http_server()) return false;
    if (!matter_setup::owns_network()) scheduled_connect();
    publish_view();
    diagnostics::print("SETUP_WIFI method=matter; portal=disabled usb_provisioning=disabled\n");
    return true;
}
void authenticated_homekit_read() { homekit_read_confirmed = true; }
void poll() {
    if (!initialized) return;
    poll_hcp_diagnostics();
    publish_control_fault(storage_fault || hap_backend::storage_fault.load() ||
                          std::strcmp(matter_setup::state(), "error") == 0);
    const auto now = now_ms();
    (void)ensure_http_server();
    ota::poll();
    if (reset_pending) factory_reset();
    advance_station_restart(now);
    static uint64_t next_connect{};
    if (!matter_setup::owns_network() && !wifi::connected() && !wifi::associated() &&
        now >= next_connect) {
        next_connect = now + 5000;
        scheduled_connect();
    }
    poll_button(now);
    {
        // Share upstream's upload/configuration guard; keep matter_setup::poll() paused during
        // OTA probation to preserve internal heap headroom for the 3-endpoint Matter node.
        const ota::ManagementGuard management(true);
        if (management && !ota::busy()) poll_matter_management();
        network::Control control;
        control.blocked = !management || ota::busy() || matter_setup::recovery_restart_required() ||
                          config.wifi_pending || waiting_for_stop || storage_fault || http_failed;
        control.allow_probe       = !matter_setup::owns_network();
        control.attempting        = !matter_setup::owns_network() && station_attempt_active.load();
        control.lease             = wifi::connected();
        control.association       = associations.load();
        control.leases            = leases.load();
        control.disconnect_reason = disconnect_reason.load();
        control.service_fault     = monitoring::service_fault();
        const auto recovery       = network::poll(now, control);
        if (!control.blocked && recovery.action != network::Action::None) {
            const bool dhcp     = recovery.action == network::Action::StartDhcp;
            const bool accepted = matter_setup::owns_network() ? matter_setup::repair_network(dhcp)
                                  : dhcp                       ? network::start_dhcp()
                                                               : reconnect();
            network::recovery_result(recovery, accepted);
            diagnostics::print("NETWORK_RECOVERY reason=%s action=%s accepted=%u\n",
                               network::reason_name(recovery.reason), dhcp ? "dhcp" : "reassociate",
                               static_cast<unsigned>(accepted));
        }
    }
    const bool connected = wifi::connected();
    monitoring::maintenance();
    if (syslog::configured() && !ota::transfer_active())
        diagnostics::log_hcp_resources(now, read_hcp_observation());
    wifi_ap_record_t access_point{};
    const bool expected_ssid = connected && esp_wifi_sta_get_ap_info(&access_point) == ESP_OK &&
                               std::strncmp(reinterpret_cast<const char*>(access_point.ssid),
                                            desired().ssid, sizeof(access_point.ssid)) == 0;
    const bool candidate_connected =
        !waiting_for_stop && new_lease_proven(connected, expected_ssid, associations.load(),
                                              leases.load(), association_baseline, lease_baseline);
    if (config.wifi_pending && !storage_fault) {
        if (radio_failed) {
            Config previous       = config;
            previous.candidate    = {};
            previous.wifi_pending = 0;
            if (persist(previous)) {
                operation = "wifi_driver_error";
                (void)reconnect();
            }
        } else if (candidate_connected) {
            if (lease_since == 0) lease_since = now;
            if (now - lease_since >= 5000) {
                Config next       = config;
                next.active       = next.candidate;
                next.candidate    = {};
                next.wifi_pending = 0;
                if (persist(next)) {
                    operation = "wifi_saved";
                }
            }
        } else {
            lease_since = 0;
            if (now >= next_checkpoint) {
                next_checkpoint = now + 30'000;
                if (rollback_step(rollback_watch, disco_class(disconnect_reason.load()),
                                  static_cast<int>((now - trial_started) / 1000)) ==
                    RollbackAction::RollBack) {
                    Config next       = config;
                    next.candidate    = {};
                    next.wifi_pending = 0;
                    if (persist(next)) {
                        operation = "wifi_rolled_back";
                        (void)reconnect();
                    }
                }
            }
        }
    }
    Request request{};
    if (xQueueReceive(requests, &request, 0) == pdTRUE) {
        Result result = execute(request);
        publish_view();
        (void)xQueueOverwrite(results, &result);
        std::memset(&request, 0, sizeof(request));
    } else
        publish_view();
}
void run_recovery_button() {
    network::suspend();
    led::Inputs stopped;
    stopped.fault = true;
    status_led::publish(stopped);
    if (!configure_button()) return;
    diagnostics::print("SETUP_RECOVERY homekit=stopped button=%s reset_hold_s=%u\n",
                       board::setup_button, static_cast<unsigned>(RESET_HOLD_MS / 1000));
    ButtonBootGate gate;
    ButtonState    state;
    for (;;) {
        ota::poll();
        if (reset_pending) factory_reset();
        const bool pressed = gpio_get_level(static_cast<gpio_num_t>(board::button_gpio)) == 0;
        // Only the reset: without HomeKit there is no commissioning window to reopen.
        if (button_boot_gate_open(gate, pressed))
            handle_button(button_update(state, pressed, now_ms()), false);
        vTaskDelay(pdMS_TO_TICKS(BUTTON_SAMPLE_MS));
    }
}
} // namespace supramatic::setup
