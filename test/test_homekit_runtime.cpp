// SPDX-License-Identifier: MIT
// Execute the native product adapter with deterministic HAP and HTTP-owner seams.
#include "homekit_adapter.hpp"
#include "hap_backend.hpp"
#include "diagnostics.hpp"
#include "hcp_bus_esp32.hpp"
#include "logic/homekit_qr.hpp"
#include "esp_app_desc.h"
#include "hap.h"
#include "esp_http_server.h"
extern "C" {
#include "esp_hap_database.h"
}
#include <cassert>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <stdexcept>
#include <array>
namespace {
hap_acc_t  accessory;
hap_serv_t garage;
unsigned   paired{}, identifies{}, reads{}, erased{}, hap_stops{}, acc_deletes{}, serv_deletes{};
unsigned   order_seq{};
std::array<unsigned, 3> last_update_seq{}, last_success_seq{};
int                     unpair_result{};
bool                    queued{}, queue_fail{}, setup_ok = true, session_closed{};
bool                    syslog_enabled = true;
const char*             memory_stage{};
void (*work)(void*);
void* work_arg;
void (*event_cb)(hap_event_t, void*);
supramatic::GarageObservation observation;
int64_t                       clock_us = 1000000;
void                          drain() {
    assert(queued);
    queued = false;
    work(work_arg);
}
} // namespace
using __hap_serv_t = hap_serv_t;
hap_serv_t* hap_char_get_parent(hap_char_t*) { return &garage; }
#include "hap_bulk_read.inc"
extern "C" {
hap_priv_t hap_priv{};
int        hap_remove_all_controllers() {
    if (unpair_result) return HAP_FAIL;
    paired = 0;
    event_cb(0, nullptr);
    return HAP_SUCCESS;
}
void hap_close_all_sessions() { session_closed = true; }
void hap_mdns_deannounce() {}
}
esp_err_t httpd_queue_work(httpd_handle_t, void (*f)(void*), void* a) {
    if (queue_fail) return ESP_FAIL;
    work     = f;
    work_arg = a;
    queued   = true;
    // Management blocks on a semaphore; execute deterministically in its simulated HTTP owner.
    if (f && supramatic::hap_backend::paired() && unpair_result) drain();
    return ESP_OK;
}
int64_t   esp_timer_get_time() { return clock_us; }
esp_err_t nvs_flash_init() { return ESP_OK; }
esp_err_t esp_read_mac(uint8_t* mac, int) {
    std::memcpy(mac, "123456", 6);
    return ESP_OK;
}
const esp_app_desc_t* esp_app_get_description() {
    static esp_app_desc_t app{};
    std::strcpy(app.version, "0.4.0-dev");
    return &app;
}
void hap_project_set_read_status(hap_char_t* c, int s) {
    if (c->status != s) c->notification = true;
    c->status = s;
    if (s == HAP_STATUS_SUCCESS && c >= &garage.chars[0] && c <= &garage.chars[2])
        last_success_seq[static_cast<size_t>(c - &garage.chars[0])] = ++order_seq;
}
void hap_project_notify(hap_char_t* c) { c->notification = true; }
int  hap_char_update_val(hap_char_t* c, hap_val_t* v) {
    // Match the pinned SDK's changed-value queueing and owner reset on no change.
    const bool changed = c == &garage.chars[2] ? c->value.b != v->b : c->value.i != v->i;
    if (changed)
        c->notification = true;
    else
        c->owner_ctrl = 0;
    c->value = *v;
    if (c >= &garage.chars[0] && c <= &garage.chars[2])
        last_update_seq[static_cast<size_t>(c - &garage.chars[0])] = ++order_seq;
    return 0;
}
const char* hap_req_get_ctrl_id(void*) { return "authenticated-controller"; }
unsigned    hap_get_paired_controller_count() { return paired; }
int         hap_init(int) { return 0; }
void        hap_set_setup_code(const char* c) {
    std::free(hap_priv.setup_code);
    hap_priv.setup_code = strdup(c);
}
int        hap_set_setup_id(const char*) { return 0; }
hap_acc_t* hap_acc_create(hap_acc_cfg_t* c) {
    accessory.cfg = *c;
    return &accessory;
}
hap_serv_t* hap_serv_garage_door_opener_create(int, int, bool) { return &garage; }
hap_char_t* hap_serv_get_char_by_uuid(hap_serv_t*, const char* u) {
    return &garage.chars[!std::strcmp(u, "current") ? 0 : !std::strcmp(u, "target") ? 1 : 2];
}
void hap_serv_set_read_cb(hap_serv_t* s, int (*f)(hap_char_t*, int*, void*, void*)) {
    s->read_cb = f;
}
void hap_serv_set_write_cb(hap_serv_t* s, int (*f)(hap_write_data_t*, int, void*, void*)) {
    s->write = f;
}
int  hap_acc_add_serv(hap_acc_t*, hap_serv_t*) { return 0; }
void hap_add_accessory(hap_acc_t*) {}
void hap_register_event_handler(void (*f)(hap_event_t, void*)) { event_cb = f; }
int  hap_start() {
    hap_priv.server = &garage;
    return 0;
}
int hap_stop() {
    ++hap_stops;
    hap_priv.server = nullptr;
    return HAP_SUCCESS;
}
void hap_acc_delete(hap_acc_t*) { ++acc_deletes; }
void hap_serv_delete(hap_serv_t*) { ++serv_deletes; }
namespace supramatic {
bool        accept_command = true;
DoorCommand last_command   = DoorCommand::None;
unsigned    submitted_commands{};
uint32_t    sequence{}, pending_stop_revision{};
bool        submit_door_command(DoorCommand command, uint32_t* revision) {
    ++submitted_commands;
    last_command = command;
    if (accept_command && revision) {
        *revision = ++sequence;
        if (command == DoorCommand::Stop) pending_stop_revision = *revision;
    }
    return accept_command;
}
bool submit_door_target(bool open, uint32_t* revision) {
    if (!submit_door_command(open ? DoorCommand::Open : DoorCommand::Close, revision)) return false;
    observation.door_control = {true, open, *revision, clock_us + GarageCommands::lifetime_us};
    return true;
}
GarageObservation read_hcp_observation() { return observation; }
namespace setup {
bool start_ok = true;
bool initialize() { return setup_ok && hap_backend::configure("63820597", "ABCD") == ESP_OK; }
bool start() { return start_ok; }
void poll() {}
void authenticated_homekit_read() { ++reads; }
void run_recovery_button() {}
} // namespace setup
namespace status_led {
void start() {}
void identify() { ++identifies; }
} // namespace status_led
namespace syslog {
bool configured() { return syslog_enabled; }
} // namespace syslog
namespace diagnostics {
void trace_memory(const char* stage) { memory_stage = stage; }
} // namespace diagnostics
namespace hap_backend {
esp_err_t erase_platform_storage() {
    ++erased;
    return ESP_OK;
}
} // namespace hap_backend
} // namespace supramatic
#if CONFIG_SUPRAMATIC_MATTER_SETUP
namespace supramatic::matter_setup {
void authenticated_homekit_read() {}
} // namespace supramatic::matter_setup
#endif
void vTaskDelay(unsigned) { throw std::runtime_error("stop owner loop"); }
void client_stop_roundtrip();
int  main() {
    using namespace supramatic;
    setup::start_ok = false;
    assert(!initialize_homekit() && !hap_backend::ready() && hap_stops == 1);
    setup::start_ok = true;
    assert(initialize_homekit() && hap_backend::ready());
    assert(std::strcmp(supramatic::hap_backend::serial(), "313233343536") == 0);
    event_cb(HAP_EVENT_CTRL_CONNECTED, nullptr);
    assert(std::strcmp(memory_stage, "hap_session_open") == 0);
    event_cb(HAP_EVENT_CTRL_DISCONNECTED, nullptr);
    assert(std::strcmp(memory_stage, "hap_session_closing") == 0);
    assert(std::strcmp(accessory.cfg.name, "supramatic-hcp-esp32") == 0 && accessory.cfg.cid == 4);
    assert(std::strcmp(hap_priv.setup_code, "638-20-597") == 0);
    assert(accessory.cfg.identify_routine(&accessory) == 0 && identifies == 1);
    for (auto& c : garage.chars) assert(c.status == HAP_STATUS_COMM_ERR);
    int status{};
    assert(garage.read_cb(&garage.chars[0], &status, nullptr, &garage) == HAP_FAIL &&
            status == HAP_STATUS_COMM_ERR);
    // The actual SDK bulk reader propagates callback failures to HTTP 207/status fields.
    // Returning SUCCESS with an error status silently creates HTTP 200 without value/status.
    observation.responder_ready = true;
    observation.published_us    = clock_us;
    auto& snapshot              = observation.garage;
    snapshot.bus_seen = snapshot.state_valid = snapshot.actuator_error_valid = true;
    snapshot.state                                                           = DoorState::Closed;
    snapshot.last_bus_us = snapshot.last_state_us = snapshot.last_error_us = clock_us;
    int             statuses[3]{};
    hap_read_data_t request[] = {{&garage.chars[0], &statuses[0]},
                                  {&garage.chars[1], &statuses[1]},
                                  {&garage.chars[2], &statuses[2]}};
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_SUCCESS);
    assert(statuses[2] == HAP_STATUS_SUCCESS && !garage.chars[2].value.b);
    // An explicitly present but invalid independent sensor must not become a clear proxy.
    snapshot.obstruction_valid   = true;
    snapshot.last_obstruction_us = clock_us + 1;
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_FAIL);
    assert(statuses[0] == HAP_STATUS_SUCCESS && statuses[1] == HAP_STATUS_SUCCESS &&
            statuses[2] == HAP_STATUS_COMM_ERR);
    assert(garage.chars[0].value.i == 1 && garage.chars[1].value.i == 1);
    diagnostics::LogWindow reports_before{}, reports_after{};
    assert(diagnostics::ram_log.window(reports_before));
    assert(hap_serv_def_bulk_read_cb(request, 2, nullptr, &garage) == HAP_SUCCESS);
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_FAIL);
    assert(diagnostics::ram_log.window(reports_after));
    assert(reports_after.last == reports_before.last); // No per-characteristic/client flood.
    // A genuinely available obstruction reading is accepted in the simulator only.
    snapshot.obstruction_valid   = true;
    snapshot.last_obstruction_us = clock_us;
    for (bool detected : {false, true}) {
        snapshot.obstruction_detected = detected;
        assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_SUCCESS);
        assert(statuses[2] == HAP_STATUS_SUCCESS && garage.chars[2].value.b == detected);
    }
    // A local stop retains the previously observed HAP goal, without submitting a command.
    snapshot.state = DoorState::Opening;
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_SUCCESS);
    assert(garage.chars[1].value.i == 0);
    snapshot.state = DoorState::Stopped;
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_SUCCESS);
    assert(garage.chars[0].value.i == 4 && garage.chars[1].value.i == 0);
    assert(last_command == DoorCommand::None);
    snapshot.obstruction_valid = false;
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_SUCCESS);
    assert(statuses[0] == HAP_STATUS_SUCCESS && statuses[1] == HAP_STATUS_SUCCESS &&
            statuses[2] == HAP_STATUS_SUCCESS && !garage.chars[2].value.b);
    snapshot.actuator_error = true;
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_SUCCESS);
    assert(garage.chars[0].value.i == 4 && garage.chars[1].value.i == 0 && garage.chars[2].value.b);
    assert(last_command == DoorCommand::None);
    snapshot.state = DoorState::HalfOpen;
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_SUCCESS);
    snapshot.actuator_error = false;
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_SUCCESS);
    assert(garage.chars[0].value.i == 4 && garage.chars[1].value.i == 0 &&
            !garage.chars[2].value.b); // Clearing the fault does not forget a known goal.
    snapshot.actuator_error_valid = false;
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_FAIL);
    for (int code : statuses) assert(code == HAP_STATUS_COMM_ERR);
    snapshot.actuator_error_valid = true;
    snapshot.actuator_error       = false;
    observation.published_us      = clock_us - bus_worker_max_age_us - 1;
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_FAIL);
    for (int code : statuses) assert(code == HAP_STATUS_COMM_ERR);
    observation.published_us = clock_us;
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_FAIL);
    assert(statuses[1] == HAP_STATUS_COMM_ERR); // Stale contact discarded the target history.
    // Value update must precede HAP_STATUS_SUCCESS when recovering from HAP_STATUS_COMM_ERR.
    observation = {};
    clock_us += 200000;
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_COMM_ERR);
    observation.responder_ready                 = true;
    observation.published_us                    = clock_us;
    observation.garage.bus_seen                 = observation.garage.state_valid =
        observation.garage.actuator_error_valid = true;
    observation.garage.last_bus_us              = observation.garage.last_state_us =
        observation.garage.last_error_us        = clock_us;
    observation.garage.state                    = DoorState::Open;
    clock_us += 200000;
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_SUCCESS && garage.chars[0].value.i == 0);
    assert(last_update_seq[0] > 0 && last_update_seq[0] < last_success_seq[0]);

    // WorkerStale grace holds periodic HomeKit refresh and target history without weakening read().
    clock_us += 200000;
    observation.published_us = observation.garage.last_bus_us = observation.garage.last_state_us =
        observation.garage.last_error_us                      = clock_us;
    observation.garage.state                                  = DoorState::Opening;
    refresh_homekit();
    if (queued) drain();
    clock_us += 200000;
    observation.published_us = observation.garage.last_bus_us = observation.garage.last_state_us =
        observation.garage.last_error_us                      = clock_us;
    observation.garage.state                                  = DoorState::Stopped;
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_SUCCESS && garage.chars[0].value.i == 4);
    assert(garage.chars[1].status == HAP_STATUS_SUCCESS && garage.chars[1].value.i == 0);

    const uint64_t grace_sample_us = clock_us;
    clock_us = grace_sample_us + bus_worker_max_age_us + 200000; // 700 ms stale worker, 700 ms bus
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_SUCCESS && garage.chars[0].value.i == 4);
    assert(garage.chars[1].status == HAP_STATUS_SUCCESS && garage.chars[1].value.i == 0);
    assert(garage.chars[2].status == HAP_STATUS_SUCCESS);

    clock_us = grace_sample_us + bus_worker_max_age_us + consumer_worker_grace_us; // 1000 ms bound
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_SUCCESS && garage.chars[1].value.i == 0);

    // Recovery after WorkerStale keeps Stopped target continuity intact.
    clock_us += 100000;
    observation.published_us = observation.garage.last_bus_us = observation.garage.last_state_us =
        observation.garage.last_error_us                      = clock_us;
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_SUCCESS && garage.chars[1].value.i == 0);

    // Direct HAP read stays strict at bus_worker_max_age_us + 1 even if refresh would hold.
    const uint64_t strict_sample_us = clock_us;
    clock_us                        = strict_sample_us + bus_worker_max_age_us + 1;
    assert(hap_serv_def_bulk_read_cb(request, 3, nullptr, &garage) == HAP_FAIL);
    for (int code : statuses) assert(code == HAP_STATUS_COMM_ERR);

    // Re-arm fresh, then verify past 1000 ms total WorkerStale ceiling expires refresh().
    clock_us += 200000;
    observation.published_us = observation.garage.last_bus_us = observation.garage.last_state_us =
        observation.garage.last_error_us                      = clock_us;
    observation.garage.state                                  = DoorState::Open;
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_SUCCESS);
    clock_us += bus_worker_max_age_us + consumer_worker_grace_us + 1;
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_COMM_ERR);
    assert(garage.chars[1].status == HAP_STATUS_COMM_ERR);

    // !responder_ready cancels WorkerStale grace immediately.
    clock_us += 200000;
    observation.responder_ready = true;
    observation.published_us = observation.garage.last_bus_us = observation.garage.last_state_us =
        observation.garage.last_error_us                      = clock_us;
    observation.garage.state                                  = DoorState::Open;
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_SUCCESS);
    clock_us += bus_worker_max_age_us + 1;
    observation.responder_ready = false;
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_COMM_ERR);

    // Physical feedback > bus_max_age_us (2 s) during WorkerStale expires immediately.
    clock_us += 200000;
    observation.responder_ready      = true;
    observation.published_us         = clock_us;
    observation.garage.last_bus_us   = clock_us;
    observation.garage.last_error_us = clock_us;
    observation.garage.last_state_us = clock_us - 1'800'000;
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_SUCCESS);
    clock_us += bus_worker_max_age_us + 1;
    refresh_homekit();
    if (queued) drain();
    assert(garage.chars[0].status == HAP_STATUS_COMM_ERR);

    observation = {};
    // Reads are acknowledged by the main owner, never directly from the HAP callback.
    assert(reads == 0);
    try {
        run_homekit();
    } catch (const std::runtime_error&) {}
    assert(reads == 1);
    if (queued) drain();
    hap_write_data_t data{&status};
    assert(garage.write(&data, 1, nullptr, nullptr) == HAP_FAIL &&
            status == HAP_STATUS_WR_ON_RDONLY);
    data.hc    = &garage.chars[1];
    data.val.i = 0;
    assert(garage.write(&data, 1, nullptr, nullptr) == HAP_SUCCESS &&
            last_command == DoorCommand::Open);
    data.val.i = 1;
    assert(garage.write(&data, 1, nullptr, nullptr) == HAP_SUCCESS &&
            last_command == DoorCommand::Close);
    accept_command = false;
    assert(garage.write(&data, 1, nullptr, nullptr) == HAP_FAIL && status == HAP_STATUS_COMM_ERR);
    data.val.i = 2;
    assert(garage.write(&data, 1, nullptr, nullptr) == HAP_FAIL &&
            status == HAP_STATUS_VAL_INVALID);
    data.val.i = -1;
    assert(garage.write(&data, 1, nullptr, nullptr) == HAP_FAIL &&
            status == HAP_STATUS_VAL_INVALID);
    refresh_homekit();
    if (queued) drain();
    clock_us += 200000;
    queue_fail = true;
    refresh_homekit();
    assert(!queued);
    queue_fail = false;
    clock_us += 200000;
    refresh_homekit();
    assert(queued);
    drain();
    client_stop_roundtrip();
    paired = 2;
    event_cb(0, nullptr);
    assert(hap_backend::paired() == 2);
    unpair_result = 1;
    assert(hap_backend::unpair() != ESP_OK && hap_backend::paired() == 2);
    // A timed-out request keeps static storage alive and fails closed, rather than reusing it.
    hap_backend::storage_fault.store(true);
    assert(hap_backend::set_code("13572468") == ESP_ERR_TIMEOUT ||
            hap_backend::set_code("13572468") == ESP_FAIL);
    if (queued) drain();
    assert(hap_backend::storage_fault.load());
    assert(std::strcmp(hap_priv.setup_code, "638-20-597") == 0);
    hap_backend::storage_fault.store(false);
    unpair_result = 0;
    assert(hap_backend::unpair() == ESP_ERR_TIMEOUT && hap_backend::storage_fault);
    assert(hap_backend::unpair() == ESP_ERR_INVALID_STATE);
    drain();
    assert(hap_backend::paired() == 0);
    setup::HapQR qr;
    assert(std::strcmp(qr.get(63820597, "TEST", 4), "X-HM://0043K1ID1TEST") == 0);
    std::free(hap_priv.setup_code);
    hap_priv.setup_code = nullptr;
    std::puts("Native HAP adapter: actual SDK bulk-read errors, bounded authenticated diagnostics, "
                "untimed setup, unavailable values, LED identify, rejected "
                "motion, HTTP ownership, checked unpair and timeout lifetime passed");
}

// Two subscribed controllers, including the writer's optimistic target cache.
// The event adapter models the pinned SDK's per-controller owner exclusion.
void client_stop_roundtrip() {
    using namespace supramatic;
    accept_command = true;
    std::array<std::array<int, 3>, 2> clients{};
    auto                              deliver = [&] {
        for (unsigned client = 0; client < clients.size(); ++client)
            for (unsigned index = 0; index < 3; ++index) {
                auto& c = garage.chars[index];
                if (!c.notification) continue;
                if (c.owner_ctrl & (1U << client)) {
                    c.owner_ctrl = 0;
                    continue;
                }
                clients[client][index] =
                    c.status == HAP_STATUS_SUCCESS
                                                     ? (index == 2 ? static_cast<int>(c.value.b) : c.value.i)
                                                     : -1;
            }
        for (auto& c : garage.chars) c.notification = false;
    };
    auto feedback = [&](DoorState state, bool fault = false) {
        clock_us += 250000;
        auto control = observation.door_control;
        if (pending_stop_revision) {
            control               = {false, false, pending_stop_revision, 0};
            pending_stop_revision = 0;
        }
        if ((fault && !observation.garage.actuator_error) ||
            static_cast<uint64_t>(clock_us) >= control.expires_us ||
            (control.open ? (state == DoorState::Open || state == DoorState::Opening)
                          : (state == DoorState::Closed || state == DoorState::Closing)))
            control.pending = false;
        observation                 = {};
        observation.door_control    = control;
        observation.responder_ready = true;
        observation.published_us    = clock_us;
        auto& s                     = observation.garage;
        s.bus_seen = s.state_valid = s.actuator_error_valid = true;
        s.last_bus_us = s.last_state_us = s.last_error_us = clock_us;
        s.state                                           = state;
        s.actuator_error                                  = fault;
        refresh_homekit();
        if (queued) drain();
    };
    auto write_target = [&](int goal) {
        int              status;
        hap_write_data_t item{&status};
        item.hc             = &garage.chars[1];
        item.val.i          = goal;
        item.hc->owner_ctrl = 1U; // SDK write path associates the first controller.
        clients[0][1]       = goal;
        assert(garage.write(&item, 1, nullptr, &garage) == HAP_SUCCESS);
        assert(status == HAP_STATUS_SUCCESS);
    };
    feedback(DoorState::Closed);
    deliver();
    write_target(0);
    deliver();
    write_target(clients[0][1] ^ 1); // The first start has yet to produce movement feedback.
    assert(last_command == DoorCommand::Stop);
    feedback(DoorState::Closed);
    deliver();
    assert(!observation.door_control.pending && clients[0][1] == 1);
    for (bool fault : {false, true})
        for (bool explicit_same_direction : {false, true})
            for (int direction : {0, 1}) {
                feedback(direction == 0 ? DoorState::Closed : DoorState::Open);
                deliver();
                const auto before = submitted_commands;
                write_target(direction);
                deliver();
                assert(clients[0][1] == direction && clients[1][1] == direction);
                feedback(direction == 0 ? DoorState::Opening : DoorState::Closing);
                deliver();
                write_target(direction ^ 1);
                assert(last_command == DoorCommand::Stop);
                assert(garage.chars[1].value.i == direction && garage.chars[1].notification);
                // Coalesce the write and corrective event, as a slow client/event queue can.
                feedback(DoorState::Stopped, fault);
                deliver();
                for (const auto& client : clients) {
                    assert(client[0] ==
                           4); // A stopped, partly open door is never an invented endpoint.
                    assert(client[1] == direction);
                }
                int             statuses[3]{};
                hap_read_data_t detail[] = {{&garage.chars[0], &statuses[0]},
                                            {&garage.chars[1], &statuses[1]},
                                            {&garage.chars[2], &statuses[2]}};
                assert(hap_serv_def_bulk_read_cb(detail, 3, nullptr, &garage) == HAP_SUCCESS);
                assert(garage.chars[0].value.i == clients[0][0] &&
                       garage.chars[1].value.i == clients[0][1]);
                assert(submitted_commands == before + 2); // Notifications/reads execute no command.
                // A tile toggle chooses the opposite goal; the expanded view may
                // explicitly request either direction. The adapter preserves that choice.
                const int next = explicit_same_direction ? direction : clients[0][1] ^ 1;
                write_target(next);
                assert(last_command == (next == 0 ? DoorCommand::Open : DoorCommand::Close));
                deliver();
                for (const auto& client : clients) assert(client[1] == next);
                assert(garage.chars[2].value.b == fault); // Fault clears only on drive feedback.
                feedback(next == 0 ? DoorState::Opening : DoorState::Closing, fault);
                feedback(next == 0 ? DoorState::Open : DoorState::Closed);
                deliver();
                assert(submitted_commands == before + 3);
                for (const auto& client : clients) assert(client[0] == next && client[1] == next);
            }
    // Externally started MovingToHalf / MovingToVent has no binary HAP CurrentDoorState; any
    // HomeKit target write must request Stop only so no follow-up travel starts after stopping.
    for (const auto preset_state : {DoorState::MovingToHalf, DoorState::MovingToVent}) {
        for (int goal : {0, 1}) {
            feedback(DoorState::Closed);
            deliver();
            feedback(preset_state);
            deliver();
            const auto before_cmds = submitted_commands;
            write_target(goal);
            assert(submitted_commands == before_cmds + 1);
            assert(last_command == DoorCommand::Stop);
            assert(pending_stop_revision != 0 && !observation.door_control.pending);
            feedback(DoorState::Stopped);
            deliver();
            assert(submitted_commands == before_cmds + 1 && !observation.door_control.pending);
            // A subsequent explicit write after stopping requests the new direction normally.
            write_target(goal);
            assert(submitted_commands == before_cmds + 2);
            assert(last_command == (goal == 0 ? DoorCommand::Open : DoorCommand::Close));
            feedback(goal == 0 ? DoorState::Opening : DoorState::Closing);
            deliver();
            assert(!observation.door_control.pending);
        }
    }
    diagnostics::LogWindow before{}, after{};
    assert(diagnostics::ram_log.window(before));
    syslog_enabled = false;
    feedback(DoorState::Stopped);
    int status;
    assert(garage.read_cb(&garage.chars[0], &status, nullptr, &garage) == HAP_SUCCESS);
    assert(diagnostics::ram_log.window(after) && after.last == before.last);
    syslog_enabled = true;
}
