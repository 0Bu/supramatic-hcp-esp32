// SPDX-License-Identifier: MIT
#include "homekit_adapter.hpp"
#include "hap_backend.hpp"
#include "provisioning.hpp"
#include "matter_setup.hpp"
#include "status_led.hpp"
#include "board_profile.hpp"
#include "hcp_bus_esp32.hpp"
#include "diagnostics.hpp"
#include "syslog.hpp"
#include "monitoring.hpp"
#include "logic/homekit_mapping.hpp"
#include "logic/pairing_config.hpp"
#include "esp_app_desc.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "hap.h"
#include "hap_apple_servs.h"
#include "hap_apple_chars.h"
extern "C" {
#include "esp_hap_database.h"
#include "esp_hap_char.h"
#include "esp_hap_pair_verify.h"
#include "esp_hap_mdns.h"
int  hap_remove_all_controllers(void);
void hap_mdns_deannounce(void);
}
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <cstdio>
#include <cstring>
#include <new>
namespace supramatic {
namespace hap_backend {
std::atomic<bool> storage_fault{};
}
namespace {
hap_serv_t*           garage{};
hap_char_t *          current{}, *target{}, *obstruction{};
std::atomic<unsigned> controllers{};
std::atomic<bool>     probe_pending{};
std::atomic<bool>     refresh_pending{}, authenticated{}, running{};
uint64_t              next_refresh{};
uint64_t              next_read_report{};
unsigned              last_read_signature  = ~0U;
unsigned              last_state_signature = ~0U;
homekit::GarageMapper value_mapper;
char                  serial[18]{};
struct Management {
    enum Kind { Code, Unpair, Erase } kind{};
    char              code[12]{};
    esp_err_t         result = ESP_FAIL;
    std::atomic<bool> pending{}, finished{};
    StaticSemaphore_t semaphore_storage{};
    SemaphoreHandle_t completed{};
} management;
void apply(hap_char_t* c, const homekit::DoorValue& value, bool boolean = false) {
    // These are authoritative hardware/quality updates, including corrections
    // to an optimistic write. The initiating controller must receive them too.
    reinterpret_cast<__hap_char_t*>(c)->owner_ctrl = 0;
    if (!value.available) {
        hap_project_set_read_status(c, HAP_STATUS_COMM_ERR);
        return;
    }
    hap_val_t val{};
    if (boolean)
        val.b = value.value;
    else
        val.i = value.value;
    (void)hap_char_update_val(c, &val);
    hap_project_set_read_status(c, HAP_STATUS_SUCCESS);
}
unsigned value_signature(const homekit::GarageValues& values) {
    return (values.current.available ? 1U : 0U) | (values.target.available ? 2U : 0U) |
           (values.obstruction.available ? 4U : 0U) | (values.current.value << 3U) |
           (values.target.value << 6U) | (values.obstruction.value << 7U) |
           (static_cast<unsigned>(values.obstruction_source) << 8U);
}
int visible_value(const homekit::DoorValue& value) {
    return value.available ? static_cast<int>(value.value) : -1;
}
void refresh_values(const homekit::GarageValues& values) {
    apply(current, values.current);
    apply(target, values.target);
    apply(obstruction, values.obstruction, true);
    const auto signature = value_signature(values);
    if (syslog::configured() && signature != last_state_signature) {
        last_state_signature = signature;
        diagnostics::print("HAP_STATE current=%d target=%d obstruction=%d source=%s\n",
                           visible_value(values.current), visible_value(values.target),
                           visible_value(values.obstruction),
                           homekit::obstruction_source_name(values.obstruction_source));
    }
}
void refresh(void*) {
    const auto  observation = read_hcp_observation();
    const auto  now         = static_cast<uint64_t>(esp_timer_get_time());
    const auto& g           = observation.garage;
    const bool  feedback_valid =
        g.state_valid && g.state != DoorState::Unknown && g.actuator_error_valid &&
        state_fresh(g, now, homekit::feedback_max_age_us) &&
        (!g.obstruction_valid ||
         observation_fresh(true, g.last_obstruction_us, now, homekit::feedback_max_age_us));
    if (!worker_stale_grace_hold(observation, now, value_mapper.current_available(), feedback_valid,
                                 g.last_error_us)) {
        refresh_values(value_mapper.update(observation, now));
    }
    refresh_pending.store(false);
    // Initial values are populated on app_main before HAP starts; they are not a HAP task sample.
    if (running.load()) monitoring::beat(monitoring::Service::Hap, true);
}
int read(hap_char_t* c, hap_status_t* status, void*, void* request) {
    const bool verified = request && hap_req_get_ctrl_id(request);
    if (verified) authenticated.store(true);
    const auto observation = read_hcp_observation();
    const auto now         = static_cast<uint64_t>(esp_timer_get_time());
    const auto values      = value_mapper.update(observation, now);
    const auto signature   = value_signature(values);
    if (verified && syslog::configured() &&
        (signature != last_read_signature || now >= next_read_report)) {
        last_read_signature = signature;
        next_read_report    = now + 30'000'000;
        diagnostics::print("HAP_READ authenticated=1 current=%u target=%u obstruction=%u "
                           "current_value=%d target_value=%d obstruction_value=%d "
                           "source=%s reasons=%u,%u,%u goal_pending=%u goal_revision=%u\n",
                           values.current.available ? 1U : 0U, values.target.available ? 1U : 0U,
                           values.obstruction.available ? 1U : 0U, visible_value(values.current),
                           visible_value(values.target), visible_value(values.obstruction),
                           homekit::obstruction_source_name(values.obstruction_source),
                           static_cast<unsigned>(values.current.reason),
                           static_cast<unsigned>(values.target.reason),
                           static_cast<unsigned>(values.obstruction.reason),
                           observation.door_control.pending ? 1U : 0U,
                           static_cast<unsigned>(observation.door_control.revision));
    }
    refresh_values(values);
    const auto value = c == current  ? values.current
                       : c == target ? values.target
                                     : values.obstruction;
    *status          = value.available ? HAP_STATUS_SUCCESS : HAP_STATUS_COMM_ERR;
    // The SDK bulk reader uses this return value to select HTTP 207 and include
    // per-characteristic status codes. Status alone would produce malformed HTTP 200 data.
    return value.available ? HAP_SUCCESS : HAP_FAIL;
}
int write(hap_write_data_t data[], int count, void*, void*) {
    bool accepted = true;
    for (int i = 0; i < count; ++i) {
        auto& item   = data[i];
        *item.status = HAP_STATUS_WR_ON_RDONLY;
        if (item.hc == target && (item.val.i < 0 || item.val.i > 1)) {
            *item.status = HAP_STATUS_VAL_INVALID;
        } else if (item.hc == target && item.val.i >= 0 && item.val.i <= 1) {
            const auto observation = read_hcp_observation();
            const auto now         = static_cast<uint64_t>(esp_timer_get_time());
            const auto before      = value_mapper.update(observation, now);
            // HAP exposes only Open and Close. An opposite write during travel
            // (or while a start is pending) is the tile's Stop gesture.
            // Externally started MovingToHalf/MovingToVent travel has no binary
            // HAP CurrentDoorState, so any HomeKit write stops it without queuing
            // a follow-up target.
            const bool binary_travelling = before.current.available &&
                                           (before.current.value == 2 || before.current.value == 3);
            const bool preset_travelling =
                bus_contact_fresh(observation, now) &&
                state_fresh(observation.garage, now, homekit::feedback_max_age_us) &&
                (observation.garage.state == DoorState::MovingToHalf ||
                 observation.garage.state == DoorState::MovingToVent);
            const bool stop =
                binary_travelling
                    ? item.val.i != before.current.value % 2
                    : preset_travelling ||
                          (before.target.available && before.target.value != item.val.i &&
                           value_mapper.goal_pending(observation.door_control, now));
            uint32_t   revision{};
            const bool queued = !hap_backend::storage_fault.load() &&
                                (stop ? submit_door_command(DoorCommand::Stop, &revision)
                                      : submit_door_target(item.val.i == 0, &revision));
            *item.status = queued ? HAP_STATUS_SUCCESS : HAP_STATUS_COMM_ERR;
            if (queued && stop)
                value_mapper.admitted_stop(revision);
            else if (queued)
                value_mapper.admitted_target(static_cast<uint8_t>(item.val.i), observation, now,
                                             revision);
            const auto values = value_mapper.update(observation, now);
            refresh_values(values);
            // The writer cached its requested value. The authoritative target
            // may be unchanged on the server, so send the correction explicitly.
            if (queued && stop && values.target.available && values.target.value != item.val.i)
                hap_project_notify(target);
            if (syslog::configured())
                diagnostics::print("HAP_WRITE target=%d accepted=%u stop=%u current=%d "
                                   "published_target=%d obstruction=%d revision=%u\n",
                                   item.val.i, queued ? 1U : 0U, stop ? 1U : 0U,
                                   visible_value(values.current), visible_value(values.target),
                                   visible_value(values.obstruction),
                                   static_cast<unsigned>(revision));
        }
        accepted = accepted && *item.status == HAP_STATUS_SUCCESS;
    }
    return accepted ? HAP_SUCCESS : HAP_FAIL;
}
int identify(hap_acc_t*) {
    status_led::identify();
    return HAP_SUCCESS;
}
void event(hap_event_t event, void*) {
    controllers.store(hap_get_paired_controller_count());
    if (event == HAP_EVENT_CTRL_CONNECTED)
        diagnostics::trace_memory("hap_session_open");
    else if (event == HAP_EVENT_CTRL_DISCONNECTED)
        diagnostics::trace_memory("hap_session_closing");
}
esp_err_t apply_code(const char* code) {
    if (!code || !setup::pairing_code_valid(code)) return ESP_ERR_INVALID_ARG;
    char formatted[11]{};
    std::snprintf(formatted, sizeof(formatted), "%.3s-%.2s-%.3s", code, code + 3, code + 5);
    hap_set_setup_code(formatted);
    return hap_priv.setup_code && !std::strcmp(hap_priv.setup_code, formatted) ? ESP_OK
                                                                               : ESP_ERR_NO_MEM;
}
void manage(void*) {
    auto result = ESP_FAIL;
    if (management.kind == Management::Code) {
        if (!hap_backend::storage_fault.load() && !hap_get_paired_controller_count())
            result = apply_code(management.code);
    } else {
        // No success is published until each controller deletion has committed and read back.
        result = hap_remove_all_controllers() == HAP_SUCCESS ? ESP_OK : ESP_FAIL;
        controllers.store(hap_get_paired_controller_count());
        if (result == ESP_OK && management.kind == Management::Erase) {
            hap_close_all_sessions();
            hap_mdns_deannounce();
            result = hap_backend::erase_platform_storage();
            // Freeze the old in-memory identity until the physical reset restarts the CPU.
            running.store(false);
            hap_backend::storage_fault.store(true);
        }
    }
    if (hap_backend::storage_fault.load() && management.kind != Management::Erase)
        result = ESP_FAIL;
    management.result = result;
    management.finished.store(true);
    xSemaphoreGive(management.completed);
}
esp_err_t submit(Management::Kind kind, const char* code = nullptr) {
    if (management.pending.load() && management.finished.load() &&
        xSemaphoreTake(management.completed, 0) == pdTRUE)
        management.pending.store(false);
    if (!running.load() || management.pending.exchange(true)) return ESP_ERR_INVALID_STATE;
    management.finished.store(false);
    management.kind   = kind;
    management.result = ESP_FAIL;
    if (code) std::snprintf(management.code, sizeof(management.code), "%s", code);
    if (httpd_queue_work(hap_priv.server, manage, nullptr) != ESP_OK) {
        management.pending.store(false);
        return ESP_FAIL;
    }
    // The request lives in static storage if the owner times out. Never free queued work.
    if (xSemaphoreTake(management.completed, pdMS_TO_TICKS(5000)) != pdTRUE) {
        hap_backend::storage_fault.store(true);
        return ESP_ERR_TIMEOUT;
    }
    management.pending.store(false);
    return management.result;
}
} // namespace
namespace hap_backend {
bool        ready() { return running.load() && !storage_fault.load(); }
unsigned    paired() { return controllers.load(); }
const char* serial() { return ::supramatic::serial; }
void        probe() {
    if (!ready() || probe_pending.exchange(true)) return;
    monitoring::expect(monitoring::Service::Hap);
    const auto result = httpd_queue_work(
        hap_priv.server,
        [](void*) {
            monitoring::beat(monitoring::Service::Hap, true);
            probe_pending.store(false);
        },
        nullptr);
    if (result != ESP_OK) probe_pending.store(false);
}
esp_err_t configure(const char* code, const char* setup_id) {
    if (running.load()) return ESP_ERR_INVALID_STATE;
    const auto result = apply_code(code);
    return result == ESP_OK && hap_set_setup_id(setup_id) == HAP_SUCCESS ? ESP_OK : ESP_FAIL;
}
esp_err_t set_code(const char* code) { return submit(Management::Code, code); }
esp_err_t unpair() { return submit(Management::Unpair); }
esp_err_t erase() { return running.load() ? submit(Management::Erase) : erase_platform_storage(); }
} // namespace hap_backend
void refresh_homekit() {
    const auto now = static_cast<uint64_t>(esp_timer_get_time()) / 1000;
    if (monitoring::degraded() || !hap_backend::ready() || now < next_refresh ||
        refresh_pending.exchange(true))
        return;
    next_refresh = now + 100;
    // Serialize database reads and notifications with the native HAP HTTP server.
    if (httpd_queue_work(hap_priv.server, refresh, nullptr) != ESP_OK) refresh_pending.store(false);
}
bool initialize_homekit() {
    if (running.load()) return true;
    if (nvs_flash_init() != ESP_OK) return false;
    monitoring::storage_ready();
    if (hap_init(HAP_TRANSPORT_WIFI) != HAP_SUCCESS || hap_backend::storage_fault.load() ||
        !setup::initialize())
        return false;
    management.completed = xSemaphoreCreateBinaryStatic(&management.semaphore_storage);
    if (!management.completed) return false;
    uint8_t mac[6]{};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) return false;
    std::snprintf(serial, sizeof(serial), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2],
                  mac[3], mac[4], mac[5]);
    hap_acc_cfg_t acc{};
    acc.name             = const_cast<char*>("supramatic-hcp-esp32");
    acc.manufacturer     = const_cast<char*>("supramatic-hcp-esp32");
    acc.model            = const_cast<char*>(board::model);
    acc.serial_num       = serial;
    acc.fw_rev           = const_cast<char*>(esp_app_get_description()->version);
    acc.pv               = const_cast<char*>("1.1");
    acc.cid              = HAP_CID_GARAGE_DOOR_OPENER;
    acc.identify_routine = identify;
    auto* accessory      = hap_acc_create(&acc);
    garage               = hap_serv_garage_door_opener_create(4, 1, false);
    auto cleanup_unadded = [&]() {
        if (garage) {
            hap_serv_delete(garage);
            garage = nullptr;
        }
        if (accessory) hap_acc_delete(accessory);
        return false;
    };
    if (!accessory || !garage) return cleanup_unadded();
    current     = hap_serv_get_char_by_uuid(garage, HAP_CHAR_UUID_CURRENT_DOOR_STATE);
    target      = hap_serv_get_char_by_uuid(garage, HAP_CHAR_UUID_TARGET_DOOR_STATE);
    obstruction = hap_serv_get_char_by_uuid(garage, HAP_CHAR_UUID_OBSTRUCTION_DETECTED);
    if (!current || !target || !obstruction) return cleanup_unadded();
    hap_serv_set_read_cb(garage, read);
    hap_serv_set_write_cb(garage, write);
    refresh(nullptr);
    if (hap_acc_add_serv(accessory, garage) != HAP_SUCCESS) return cleanup_unadded();
    hap_add_accessory(accessory);
    hap_register_event_handler(event);
    if (hap_start() != HAP_SUCCESS || hap_backend::storage_fault.load()) {
        hap_stop();
        return false;
    }
    controllers.store(hap_get_paired_controller_count());
    running.store(true);
    if (!setup::start()) {
        running.store(false);
        hap_stop();
        return false;
    }
    return true;
}
void run_homekit() {
    status_led::start();
    bool initialized{};
    try {
        initialized = initialize_homekit();
    } catch (...) {
        monitoring::fault(monitoring::Service::Owner);
    }
    if (!initialized) {
        ESP_LOGE("homekit", "Initialization failed; HCP continues, no automatic erase");
        monitoring::fault(monitoring::Service::Owner);
        setup::run_recovery_button();
        return;
    }
    uint64_t next_stack{};
    for (;;) {
        try {
            if (authenticated.exchange(false)) {
                setup::authenticated_homekit_read();
            }
            refresh_homekit();
            setup::poll();
            const auto now    = static_cast<uint64_t>(esp_timer_get_time()) / 1000;
            const bool sample = now >= next_stack;
            if (sample) next_stack = now + 1000;
            monitoring::beat(monitoring::Service::Owner, sample);
        } catch (...) {
            // Retire this iteration; no successful heartbeat and no replay of its commands.
            monitoring::fault(monitoring::Service::Owner);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}
} // namespace supramatic
