// SPDX-License-Identifier: MIT
#include "hcp_bus_esp32.hpp"
#include "monitoring.hpp"
#include "hcp_bus.hpp"
#include "logic/door_receipt.hpp"
#include "logic/door_target.hpp"
#ifdef SUPRAMATIC_HCP_ULP
#include "hcp_ulp.hpp"
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
#include "hcp_ulp_migration.hpp"
#include "ulp/resident_image.hpp"
#endif
#endif
#include "board_profile.hpp"
#include "diagnostics.hpp"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <atomic>
#ifdef SUPRAMATIC_PROFILE_HOMEKIT
#include "logic/hcp_trace_log.hpp"
#include "ota.hpp"
#include "hap_backend.hpp"
#include "syslog.hpp"
#endif

namespace supramatic {
namespace {
#ifndef SUPRAMATIC_HCP_ULP
constexpr auto port = static_cast<uart_port_t>(board::uart_number);
#endif
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
// The temporary keeper, restoration and paced verifier are nested under this
// sole owner. Keep its ordinary 1024-byte safety reserve during those calls.
constexpr uint32_t task_stack_bytes = 8192;
#else
// Singleton worker state lives in static storage so 4096 B keeps >1024 B reserve.
constexpr uint32_t task_stack_bytes = 4096;
#endif
StaticTask_t  task_storage;
StackType_t   task_stack[task_stack_bytes / sizeof(StackType_t)];
TaskHandle_t  bus_task{};
StaticQueue_t readiness_storage;
uint8_t       readiness_buffer[sizeof(uint32_t)];
QueueHandle_t readiness{};
StaticQueue_t snapshot_storage;
uint8_t       snapshot_buffer[sizeof(GarageObservation)];
QueueHandle_t snapshots{};
#ifndef SUPRAMATIC_HCP_ULP
QueueHandle_t uart_events{};
#endif
#ifdef SUPRAMATIC_HCP_ULP
UlpHcpBus bus;
#else
HcpBus bus(port);
#endif
// The UART owner timestamps commands directly with esp_timer. The retained LP orders
// motion against faults in RTC ticks, so take that stamp at the original decision.
uint64_t motion_clock_ticks() {
#ifdef SUPRAMATIC_HCP_ULP
    return UlpHcpBus::motion_clock_ticks();
#else
    return 0;
#endif
}
bool submit_motion(DoorCommand command, uint64_t now, uint64_t expires,
                   [[maybe_unused]] uint64_t admission_ticks,
                   [[maybe_unused]] uint64_t position_window_us = 0) {
#ifdef SUPRAMATIC_HCP_ULP
    return bus.submit(command, now, expires, admission_ticks, position_window_us);
#else
    return bus.submit(command, now, expires);
#endif
}
struct Intent {
    uint64_t    expires{}, admission_ticks{};
    uint32_t    generation{}, epoch{}, fault_sequence{};
    DoorCommand command{};
    bool        admission_fault{};
    uint8_t     target_200{};
};
StaticQueue_t     goal_storage, stop_storage;
uint8_t           goal_buffer[sizeof(Intent)], stop_buffer[sizeof(Intent)];
QueueHandle_t     goals{}, stops{};
StaticSemaphore_t door_admission_storage;
SemaphoreHandle_t door_admission{};
class AdmissionLock {
public:
    explicit AdmissionLock(TickType_t wait)
        : held_(door_admission && xSemaphoreTake(door_admission, wait) == pdTRUE) {}
    ~AdmissionLock() {
        if (held_) (void)xSemaphoreGive(door_admission);
    }
    explicit operator bool() const { return held_; }
    AdmissionLock(const AdmissionLock&)            = delete;
    AdmissionLock& operator=(const AdmissionLock&) = delete;

private:
    bool held_;
};
enum class BusOwnerState : uint8_t { NotStarted, Starting, Active, Failed };
std::atomic<BusOwnerState> bus_owner_state{BusOwnerState::NotStarted};
std::atomic<bool>          reset_inhibited{};
std::atomic<bool>          reset_inhibit_ack{};
std::atomic<bool>          control_fault{};
portMUX_TYPE               light_mux = portMUX_INITIALIZER_UNLOCKED;
LightTarget                light_target;
std::atomic<uint32_t>      update_request{}, update_ack{}, update_release{}, admission_epoch{};
std::atomic<uint32_t>      pause_request{}, pause_ack{};
std::atomic<uint32_t>      door_revision{};
uint32_t                   update_sequence{}; // serialized by the OTA activity guard
struct BusEvent {
    uint16_t kind, value;
    uint32_t age_ms;
};
BusEvent              events[8];
std::atomic<unsigned> event_write{}, event_read{}, event_drops{};
BusDiagnostics        event_diagnostics{}; // sole worker writes, copied with each snapshot
GarageObservation     worker_observation{};
DoorTarget            worker_door_target;
DoorReceipt           worker_door_receipt;
void                  bus_event(uint16_t kind, uint16_t value, uint32_t age = 0) {
    const auto write = event_write.load(std::memory_order_relaxed);
    if (write - event_read.load(std::memory_order_acquire) == 8) {
        ++event_drops;
        return;
    }
    events[write % 8] = {kind, value, age};
    event_write.store(write + 1, std::memory_order_release);
}
bool commands_inhibited() {
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    if (!ulp::motion_kernel_ready() || !ulp_migration::motion_allowed()) return true;
#endif
#ifdef SUPRAMATIC_PROFILE_HOMEKIT
    if (monitoring::inhibited() || ota::busy() || ota::recovery_inhibits_motion() ||
        hap_backend::storage_fault.load())
        return true;
#endif
    return reset_inhibited.load() || control_fault.load() || update_request.load() != 0;
}

#ifdef SUPRAMATIC_PROFILE_HOMEKIT
// Bounded forensic trail for motion decisions: the syslog/ring log is the only place where a
// rejected or inserted command is visible after an incident.
const char* command_name(DoorCommand command) {
    switch (command) {
    case DoorCommand::Open:
        return "open";
    case DoorCommand::Close:
        return "close";
    case DoorCommand::Stop:
        return "stop";
    case DoorCommand::LightOn:
        return "light_on";
    case DoorCommand::LightOff:
        return "light_off";
    case DoorCommand::OpenTarget:
        return "target_open";
    case DoorCommand::CloseTarget:
        return "target_close";
    case DoorCommand::Position:
        return "position";
    case DoorCommand::None:
        break;
    }
    return "none";
}
unsigned bus_age_ms(const GarageSnapshot& garage, uint64_t now_us) {
    return garage.bus_seen && now_us >= garage.last_bus_us
               ? static_cast<unsigned>((now_us - garage.last_bus_us) / 1000)
               : 0xFFFFFFFFU;
}
void report_admission(DoorCommand command, const GarageSnapshot& garage, uint64_t now_us,
                      bool accepted, const char* reason, uint8_t target_200 = 0) {
    if (command == DoorCommand::Position) {
        diagnostics::print(
            "HCP_CMD command=position target_200=%u accepted=%u state=%u age_ms=%u reason=%s\n",
            static_cast<unsigned>(target_200), accepted ? 1U : 0U,
            static_cast<unsigned>(garage.state), bus_age_ms(garage, now_us),
            reason == nullptr ? "ok" : reason);
        return;
    }
    diagnostics::print("HCP_CMD command=%s accepted=%u state=%u age_ms=%u reason=%s\n",
                       command_name(command), accepted ? 1U : 0U,
                       static_cast<unsigned>(garage.state), bus_age_ms(garage, now_us),
                       reason == nullptr ? "ok" : reason);
}
#else
void report_admission(DoorCommand, const GarageSnapshot&, uint64_t, bool, const char*,
                      uint8_t = 0) {}
#endif

bool transmit_drained(TickType_t wait) {
#ifdef SUPRAMATIC_HCP_ULP
    (void)wait;
    return bus.drained();
#else
    return uart_wait_tx_done(port, wait) == ESP_OK;
#endif
}
bool update_transmit_drained(uint64_t now_us, TickType_t wait) {
#ifdef SUPRAMATIC_HCP_ULP
    (void)wait;
    return bus.update_inhibit_confirmed(now_us);
#else
    (void)now_us;
    return uart_wait_tx_done(port, wait) == ESP_OK;
#endif
}
bool reset_transmit_drained(uint64_t now_us, TickType_t wait) {
#ifdef SUPRAMATIC_HCP_ULP
    (void)wait;
    return bus.reset_inhibit_confirmed(now_us);
#else
    (void)now_us;
    return uart_wait_tx_done(port, wait) == ESP_OK;
#endif
}
void bus_worker(void*) {
#ifdef SUPRAMATIC_HCP_ULP
    const esp_err_t result = bus.start() ? ESP_OK : ESP_FAIL;
#else
    // ISR allocation happens on this task's core. No direction GPIO for A131.
    uart_config_t config{};
    config.baud_rate  = board::baud_rate;
    config.data_bits  = UART_DATA_8_BITS;
    config.parity     = UART_PARITY_EVEN;
    config.stop_bits  = UART_STOP_BITS_1;
    config.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
    config.source_clk = UART_SCLK_DEFAULT;
    esp_err_t result  = gpio_set_level(static_cast<gpio_num_t>(board::tx_gpio), 1);
    if (result == ESP_OK)
        result = gpio_set_direction(static_cast<gpio_num_t>(board::tx_gpio), GPIO_MODE_OUTPUT);
    if (result == ESP_OK) result = uart_param_config(port, &config);
    if (result == ESP_OK)
        result = uart_set_pin(port, board::tx_gpio, board::rx_gpio, UART_PIN_NO_CHANGE,
                              UART_PIN_NO_CHANGE);
    if (result == ESP_OK) result = uart_driver_install(port, 1024, 0, 16, &uart_events, 0);
    // 10 symbols at 57600 8E1 are 1910 us, beyond the 1750-us RTU gap. Preserve
    // event sizes/timeouts instead of replacing wire boundaries with task wakeup times.
    if (result == ESP_OK) result = uart_set_rx_timeout(port, 10);
    if (result == ESP_OK) uart_set_always_rx_timeout(port, true);
#endif
    bus_owner_state.store(result == ESP_OK ? BusOwnerState::Active : BusOwnerState::Failed);
    // This queue outlives app_main, including initialization finishing AFTER the
    // caller's timeout. Never notify a possibly deleted main-task handle.
    const uint32_t ready = result == ESP_OK ? 1U : 2U;
    (void)xQueueOverwrite(readiness, &ready);
    if (result != ESP_OK) {
#ifdef SUPRAMATIC_HCP_ULP
        worker_observation           = GarageObservation{};
        worker_observation.transport = bus.diagnostics();
        (void)xQueueOverwrite(snapshots, &worker_observation);
        // Leave an unknown retained owner untouched. No automatic retry or reset.
#else
        // No restart/retry loop; leave TX high. No bus exists yet to preserve.
#endif
        vTaskDelete(nullptr);
        return;
    }

    uint64_t next_stack_sample{};
    uint32_t stack_free_bytes{};
    bool     last_light_on{};
    bool     last_light_valid{};
    uint32_t active_pause_sequence{};
    worker_door_target  = DoorTarget{};
    worker_door_receipt = DoorReceipt{};
    auto& door_target   = worker_door_target;
    auto& door_receipt  = worker_door_receipt;
#ifdef SUPRAMATIC_PROFILE_HOMEKIT
    uint32_t                         logged_target_revision{};
    DoorTarget::Phase                logged_target_phase{};
    diagnostics::FeedbackDropTracker feedback_drop;
#endif
    for (;;) {
#ifndef SUPRAMATIC_HCP_ULP
        // If the event queue fills, bytes and event sizes may no longer correspond.
        if (uxQueueMessagesWaiting(uart_events) >= 16) {
            ++event_diagnostics.event_drops;
            (void)uart_flush_input(port);
            (void)xQueueReset(uart_events);
            bus.rx_error(static_cast<uint64_t>(esp_timer_get_time()));
        }
        uart_event_t event{};
        const bool   have_event = xQueueReceive(uart_events, &event, pdMS_TO_TICKS(1)) == pdTRUE;
        bool         rx_fault{};
        if (have_event && event.type != UART_DATA) {
            switch (event.type) {
            case UART_FIFO_OVF:
                ++event_diagnostics.fifo_overflows;
                rx_fault = true;
                break;
            case UART_BUFFER_FULL:
                ++event_diagnostics.buffer_full;
                rx_fault = true;
                break;
            case UART_PARITY_ERR:
                ++event_diagnostics.parity_errors;
                rx_fault = true;
                break;
            case UART_FRAME_ERR:
                ++event_diagnostics.frame_errors;
                rx_fault = true;
                break;
            case UART_BREAK:
                ++event_diagnostics.breaks;
                rx_fault = true;
                break;
            default:
                break;
            }
            if (rx_fault) {
                (void)uart_flush_input(port);
                (void)xQueueReset(uart_events); // flushed bytes no longer match queued sizes
                bus.rx_error(static_cast<uint64_t>(esp_timer_get_time()));
                bus_event(3, static_cast<uint16_t>(event.type));
            }
        }
#else
        vTaskDelay(pdMS_TO_TICKS(1));
#ifdef SUPRAMATIC_PROFILE_HOMEKIT
        if (syslog::configuration_loaded()) bus.set_diagnostics(syslog::configured());
#endif
        bus.set_inhibited(commands_inhibited());
        if (bus.poll(static_cast<uint64_t>(esp_timer_get_time()))) {
            // Invalidate queued tickets and plans admitted before the LP lease lapsed.
            portENTER_CRITICAL(&light_mux);
            admission_epoch.fetch_add(1);
            light_target.clear();
            portEXIT_CRITICAL(&light_mux);
            door_receipt.finish(DoorReceiptState::Unknown);
        }
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
        ulp_migration::run_pending(bus);
#endif
#endif
        door_target.observe_fault(bus.snapshot(), bus.counters().broadcasts,
                                  bus.raw_broadcast_us());
        auto       command_now = static_cast<uint64_t>(esp_timer_get_time());
        const auto action_word = bus.take_last_action();
        const bool was_pending = door_target.status().pending;
        door_target.pulse(action_word, command_now);
        if (action_word && was_pending && !door_target.status().pending) bus.cancel_motion();
        if (action_word && door_target.reason() == DoorTarget::Reason::External &&
            door_receipt.status().command != DoorCommand::Stop)
            door_receipt.finish(DoorReceiptState::Unknown);
        Intent intent{};
        if (commands_inhibited()) {
            bool retired = false;
            {
                AdmissionLock lock(0); // The sole HCP owner never waits for a producer.
                if (lock) {
                    (void)xQueueReset(goals);
                    (void)xQueueReset(stops);
                    retired = true;
                }
            }
            portENTER_CRITICAL(&light_mux);
            light_target.clear();
            portEXIT_CRITICAL(&light_mux);
            bus.cancel_commands();
            door_target.interrupt(door_revision.load());
            door_receipt.finish(DoorReceiptState::Unknown);
            const auto request = update_request.load();
            // Live-bus OTA requires full healthy drain; quiet disconnected OTA confirms inhibition
            // once the fault-free resident passes its control lease. Physical reset and recovery
            // reboot also avoid deadlocking on a faulted or halted ULP.
            if (retired && request && update_ack.load() != request &&
                update_transmit_drained(command_now, pdMS_TO_TICKS(10)))
                update_ack.store(request);
            if (retired && reset_inhibited.load() && !reset_inhibit_ack.load() &&
                reset_transmit_drained(command_now, pdMS_TO_TICKS(10)))
                reset_inhibit_ack.store(true);
            if (request && update_ack.load() == request && update_release.load() == request) {
                bus.end_pause();
                pause_ack.store(0);
                update_request.store(0); // Only the owner can release after retiring old intents.
            }
            const auto pause_sequence = pause_request.load();
            if (request && update_ack.load() == request && update_release.load() != request &&
                pause_sequence == request && active_pause_sequence != request) {
                active_pause_sequence = request;
                bus.request_pause(command_now, request);
                bus_event(4, 1);
            }
        } else {
            bool have_intent = false, stop = false;
            {
                AdmissionLock lock(0);
                if (lock) {
                    stop = xQueueReceive(stops, &intent, 0) == pdTRUE;
                    if (stop && intent.epoch == admission_epoch.load())
                        (void)xQueueReset(goals); // A Stop only retires goals in its own epoch.
                    have_intent = stop || xQueueReceive(goals, &intent, 0) == pdTRUE;
                }
            }
            command_now = static_cast<uint64_t>(esp_timer_get_time());
            if (have_intent) {
                door_receipt.begin(intent.generation, intent.command, command_now, intent.expires,
                                   bus.raw_broadcast_us());
                if (command_now >= intent.expires) door_receipt.finish(DoorReceiptState::Expired);
            }
            if (have_intent && stop && intent.epoch == admission_epoch.load()) {
                door_target.interrupt(intent.generation, intent.expires);
                if (command_now < intent.expires && intent.epoch == admission_epoch.load())
                    door_receipt.stage(submit_motion(DoorCommand::Stop, command_now, intent.expires,
                                                     intent.admission_ticks));
                else {
                    bus.cancel_motion();
                    door_receipt.finish(DoorReceiptState::Unknown);
                }
            } else if (have_intent && command_now < intent.expires &&
                       intent.epoch == admission_epoch.load()) {
                if (intent.command == DoorCommand::Position) {
                    door_target.request_position(intent.target_200, intent.admission_fault,
                                                 intent.expires - GarageCommands::lifetime_us,
                                                 intent.expires, intent.generation, intent.epoch,
                                                 intent.admission_ticks, intent.fault_sequence);
                } else {
                    door_target.request(intent.command == DoorCommand::Open, intent.admission_fault,
                                        intent.expires - GarageCommands::lifetime_us,
                                        intent.expires, intent.generation, intent.epoch,
                                        intent.admission_ticks);
                }
                door_receipt.limit(door_target.status().expires_us);
            } else if (have_intent) {
                door_receipt.finish(DoorReceiptState::Unknown);
            }
            const auto motion_sample = bus.snapshot();
            const auto motion_action = door_target.poll(
                motion_sample, command_now, admission_epoch.load(), !commands_inhibited());
            if (motion_action.kind == DoorTarget::Kind::Cancel ||
                motion_action.kind == DoorTarget::Kind::Settled)
                bus.cancel_motion(); // Retire unsent intents even after external goal completion.
            if (motion_action.kind == DoorTarget::Kind::Settled &&
                door_receipt.status().command == DoorCommand::Position)
                door_receipt.finish(DoorReceiptState::TargetObserved);
            if (motion_action.kind == DoorTarget::Kind::Cancel)
                door_receipt.finish(door_target.reason() == DoorTarget::Reason::Expired
                                        ? DoorReceiptState::Expired
                                        : DoorReceiptState::Unknown);
            if (motion_action.kind == DoorTarget::Kind::Send) {
                const bool original = motion_action.admission_ticks != 0;
                uint64_t   ticks    = motion_action.admission_ticks;
#ifdef SUPRAMATIC_HCP_ULP
                if (!original) {
                    // A later position step is authorized by the latest full frame the
                    // planner actually saw. A fault after that frame can still veto it on
                    // the LP, even if it arrives before the HP submits this step.
                    ticks = bus.motion_feedback_ticks();
                    if (ticks && ticks < door_target.admission_ticks())
                        ticks = door_target.admission_ticks();
                }
#endif
                const bool staged =
                    submit_motion(motion_action.command, command_now, motion_action.expires, ticks,
                                  original ? 0 : motion_action.expires - command_now);
                if (!staged) {
                    door_target.rejected();
                    door_receipt.finish(DoorReceiptState::Rejected);
                } else if (motion_action.command != DoorCommand::Stop ||
                           door_receipt.status().command == DoorCommand::Position) {
                    door_receipt.stage(true);
                }
            }
            const auto light_sample = bus.snapshot();
            portENTER_CRITICAL(&light_mux);
            const auto light_action =
                light_target.poll(light_sample, command_now, admission_epoch.load(), true);
            portEXIT_CRITICAL(&light_mux);
            if (light_action.kind == LightTarget::Kind::Cancel) {
                bus.cancel_light();
                bus_event(5, 2);
            } else if (light_action.kind == LightTarget::Kind::Send) {
                const bool accepted =
                    bus.submit(light_action.target ? DoorCommand::LightOn : DoorCommand::LightOff,
                               command_now, light_action.expires);
                if (!accepted) {
                    portENTER_CRITICAL(&light_mux);
                    light_target.rejected(light_action.revision);
                    portEXIT_CRITICAL(&light_mux);
                }
                bus_event(5, static_cast<uint16_t>((accepted ? 1U : 3U) |
                                                   (light_action.target ? 0x10U : 0U)));
            } else if (light_action.kind == LightTarget::Kind::Settled) {
                bus_event(5, static_cast<uint16_t>(4U | (light_action.target ? 0x10U : 0U)));
            }
        }
#ifndef SUPRAMATIC_HCP_ULP
        if (have_event && event.type == UART_DATA)
            bus.receive_event(event.size, event.timeout_flag, command_now);
#endif
        const auto now = static_cast<uint64_t>(esp_timer_get_time());
        bus.poll_pause(now);
        const auto pause = bus.pause();
        if (pause.active && pause.confirmed && !pause.transport_fault &&
            pause_request.load() == active_pause_sequence && transmit_drained(0)) {
            if (pause_ack.exchange(active_pause_sequence) != active_pause_sequence)
                bus_event(4, 2, static_cast<uint32_t>((now - pause.requested_us) / 1000));
        } else {
            pause_ack.store(0);
        }
        // Lamp feedback is the only remote proof that a light command reached the drive.
        const auto light = bus.snapshot();
        if (light.light_valid && (!last_light_valid || light.light_on != last_light_on)) {
            bus_event(1, light.light_on ? 1U : 0U);
        }
        last_light_valid = light.light_valid;
        last_light_on    = light.light_on;
#ifdef SUPRAMATIC_HCP_ULP
        const bool bus_healthy = bus.healthy();
#else
        const bool bus_healthy = true;
#endif
#ifdef SUPRAMATIC_PROFILE_HOMEKIT
        diagnostics::FeedbackDropEvent drop{};
        if (syslog::configured() && feedback_drop.observe(light, bus_healthy, drop))
            bus_event(7, drop.raw_state, drop.packed);
        const auto target_status = door_target.status();
        if (syslog::configured() && (logged_target_revision != target_status.revision ||
                                     logged_target_phase != door_target.phase())) {
            bus_event(6,
                      static_cast<uint16_t>(static_cast<unsigned>(door_target.phase()) |
                                            (static_cast<unsigned>(door_target.reason()) << 4U) |
                                            (target_status.open ? 0x100U : 0U)),
                      target_status.revision);
            logged_target_revision = target_status.revision;
            logged_target_phase    = door_target.phase();
        }
        if (action_word != 0) bus_event(2, action_word, bus_age_ms(bus.snapshot(), now));
#endif
        const bool sample_stack = now >= next_stack_sample;
        if (sample_stack) {
            // ESP-IDF reports this high-water mark in bytes, including on ESP32-S3.
            stack_free_bytes  = uxTaskGetStackHighWaterMark(nullptr);
            next_stack_sample = now + 1'000'000;
        }
        worker_observation                   = GarageObservation{bus.snapshot(), bus_healthy, now};
        auto& observation                    = worker_observation;
        observation.counters                 = bus.counters();
        observation.transport                = bus.diagnostics();
        observation.transport.pause          = pause;
        observation.transport.fifo_overflows = event_diagnostics.fifo_overflows;
        observation.transport.buffer_full    = event_diagnostics.buffer_full;
        observation.transport.parity_errors += event_diagnostics.parity_errors;
        observation.transport.frame_errors += event_diagnostics.frame_errors;
        observation.transport.breaks          = event_diagnostics.breaks;
        observation.transport.log_drops       = event_drops.load();
        observation.transport.event_drops     = event_diagnostics.event_drops;
        observation.transport.expired_intents = bus.expired_intents();
        observation.stack_free_bytes          = stack_free_bytes;
        door_target.observe_fault(observation.garage, observation.counters.broadcasts,
                                  bus.raw_broadcast_us());
        observation.door_fault_sequence = door_target.fault_sequence();
        observation.door_control        = door_target.status();
        door_receipt.observe(observation, now, bus.raw_broadcast_us());
        observation.door_receipt = door_receipt.status();
        (void)xQueueOverwrite(snapshots, &observation);
#ifdef SUPRAMATIC_PROFILE_HOMEKIT
        monitoring::bus_progress(observation);
        monitoring::beat(monitoring::Service::Bus, sample_stack);
        monitoring::recovery_tick(observation);
#endif
    }
}
} // namespace

bool start_hcp_responder() {
    if (bus_task != nullptr) return false;
    readiness = xQueueCreateStatic(1, sizeof(uint32_t), readiness_buffer, &readiness_storage);
    if (readiness == nullptr) return false;
    snapshots =
        xQueueCreateStatic(1, sizeof(GarageObservation), snapshot_buffer, &snapshot_storage);
    if (snapshots == nullptr) return false;
    goals = xQueueCreateStatic(1, sizeof(Intent), goal_buffer, &goal_storage);
    stops = xQueueCreateStatic(1, sizeof(Intent), stop_buffer, &stop_storage);
    if (!goals || !stops) return false;
    door_admission = xSemaphoreCreateMutexStatic(&door_admission_storage);
    if (!door_admission) return false;
    bus_owner_state.store(BusOwnerState::Starting);
    bus_task = xTaskCreateStaticPinnedToCore(bus_worker, "hcp", task_stack_bytes, nullptr, 20,
                                             task_stack, &task_storage, 1);
    if (bus_task == nullptr) {
        bus_owner_state.store(BusOwnerState::Failed);
        return false;
    }
    uint32_t result{};
#ifdef SUPRAMATIC_HCP_ULP
    // Warm attachment keeps the paced code hash (~1.7 s). Cold verification
    // batches reads before ARM. Both finish before other startup SHA users.
    constexpr unsigned startup_wait_ms = 3000;
#else
    constexpr unsigned startup_wait_ms = 500;
#endif
    return xQueueReceive(readiness, &result, pdMS_TO_TICKS(startup_wait_ms)) == pdTRUE &&
           result == 1;
}

void inhibit_door_commands() {
    if (!reset_inhibited.exchange(true)) admission_epoch.fetch_add(1);
}
bool confirm_door_inhibit(uint32_t wait_ms) {
    if (!reset_inhibited.load()) inhibit_door_commands();
    for (uint32_t elapsed = 0;; ++elapsed) {
        const auto owner = bus_owner_state.load();
        if (owner == BusOwnerState::NotStarted || owner == BusOwnerState::Failed) {
            if (door_admission && (goals || stops)) {
                AdmissionLock lock(pdMS_TO_TICKS(20));
                if (!lock) return false;
                if (goals) (void)xQueueReset(goals);
                if (stops) (void)xQueueReset(stops);
            } else {
                if (goals) (void)xQueueReset(goals);
                if (stops) (void)xQueueReset(stops);
            }
            return true;
        }
        if (owner == BusOwnerState::Active && reset_inhibit_ack.load()) return true;
        if (elapsed >= wait_ms) return false;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}
void publish_control_fault(bool fault) { control_fault.store(fault); }
bool request_update_inhibit() {
    if (!bus_task || update_request.load()) return false;
    if (++update_sequence == 0) ++update_sequence;
    update_request.store(update_sequence);
    admission_epoch.fetch_add(1);
    return true;
}
bool update_inhibit_acknowledged() {
    const auto request = update_request.load();
    return request && update_ack.load() == request && update_release.load() != request;
}
bool acquire_update_inhibit() {
    if (!request_update_inhibit()) return false;
#ifdef SUPRAMATIC_HCP_ULP
    constexpr unsigned wait_ms = 650;
#else
    constexpr unsigned wait_ms = 200;
#endif
    for (unsigned i = 0; i < wait_ms; ++i) {
        if (update_inhibit_acknowledged()) return true;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return false; // caller releases after rejecting the upload; no flash has started
}
void release_update_inhibit() {
    pause_request.store(0);
    pause_ack.store(0);
    update_release.store(update_request.load());
}
bool acquire_hcp_pause(hcp::PauseReport* result) {
#ifdef SUPRAMATIC_HCP_ULP
    // This is only the motor-pause API. The separate retained-ULP transaction
    // guard never fabricates a drive acknowledgement from a keeper receipt.
    if (result) *result = {};
    return false;
#else
    if (result) *result = {};
    const auto request = update_request.load();
    if (!request || update_ack.load() != request || update_release.load() == request ||
        pause_request.load())
        return false;
    const auto now         = static_cast<uint64_t>(esp_timer_get_time());
    const auto observation = read_hcp_observation();
    const auto state       = observation.garage.state;
    if (!bus_contact_fresh(observation, now) || !motion_feedback_valid(observation.garage, now) ||
        (state != DoorState::Closed && state != DoorState::Open && state != DoorState::Stopped))
        return false;
    pause_ack.store(0);
    pause_request.store(request);
    for (unsigned i = 0; i < 1600; ++i) {
        const auto observed = read_hcp_observation().transport.pause;
        if (observed.generation == request) {
            if (result) *result = observed;
            if (hcp_pause_valid()) return true;
            if (observed.active && (observed.timed_out || observed.transport_fault)) break;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return false;
#endif
}
bool hcp_pause_valid() {
    const auto request = pause_request.load();
    if (!request || update_request.load() != request || update_ack.load() != request ||
        pause_ack.load() != request || update_release.load() == request)
        return false;
    const auto  observation = read_hcp_observation();
    const auto& pause       = observation.transport.pause;
    return pause.generation == request && pause.active && pause.confirmed &&
           !pause.transport_fault && !pause.timed_out &&
           observation_fresh(observation.responder_ready, observation.published_us,
                             static_cast<uint64_t>(esp_timer_get_time()), bus_worker_max_age_us);
}
void poll_hcp_diagnostics() {
#ifdef SUPRAMATIC_PROFILE_HOMEKIT
    // Formatting and USB/Syslog I/O never run on the timing-sensitive bus owner.
    for (unsigned count = 0; count < 8; ++count) {
        const auto read = event_read.load(std::memory_order_relaxed);
        if (read == event_write.load(std::memory_order_acquire)) break;
        const auto event = events[read % 8];
        event_read.store(read + 1, std::memory_order_release);
        if (event.kind == 1)
            diagnostics::print("HCP_LIGHT on=%u valid=1\n", event.value);
        else if (event.kind == 2)
            diagnostics::print("HCP_PULSE word=0x%04x age_ms=%u\n", event.value,
                               static_cast<unsigned>(event.age_ms));
        else if (event.kind == 4)
            diagnostics::print("HCP_PAUSE state=%s ack_ms=%u\n",
                               event.value == 2 ? "confirmed" : "requested",
                               static_cast<unsigned>(event.age_ms));
        else if (event.kind == 5) {
            const char* state = (event.value & 0xfU) == 1   ? "dispatch"
                                : (event.value & 0xfU) == 2 ? "cancelled"
                                : (event.value & 0xfU) == 3 ? "rejected"
                                                            : "settled";
            diagnostics::print("HCP_LIGHT_TARGET state=%s on=%u\n", state,
                               (event.value & 0x10U) ? 1U : 0U);
        } else if (event.kind == 6) {
            if (syslog::configured())
                diagnostics::print("HCP_TARGET phase=%s reason=%s target=%s revision=%u\n",
                                   DoorTarget::phase_name(event.value & 0xfU),
                                   DoorTarget::reason_name((event.value >> 4U) & 0xfU),
                                   (event.value & 0x100U) ? "open" : "close",
                                   static_cast<unsigned>(event.age_ms));
        } else if (event.kind == 7) {
            if (syslog::configured())
                diagnostics::print_feedback_drop(event.value, event.age_ms, diagnostics::print);
        } else
            diagnostics::print("HCP_UART error=%u\n", event.value);
    }
#endif
}
// Retire only an unsent target. An already dispatched toggle still needs feedback.
void cancel_light_command() {
    portENTER_CRITICAL(&light_mux);
    light_target.cancel_pending();
    portEXIT_CRITICAL(&light_mux);
}
namespace {
bool queue_door_request(DoorCommand command, uint32_t* revision, uint8_t target_200 = 0) {
    const auto epoch           = admission_epoch.load();
    const auto observation     = read_hcp_observation();
    const auto admission_ticks = motion_clock_ticks();
    const auto now             = static_cast<uint64_t>(esp_timer_get_time());
    if (commands_inhibited()) {
        report_admission(command, observation.garage, now, false, "inhibited", target_200);
        return false;
    }
    if (!goals || !stops || !door_admission) return false;
    if (!bus_contact_fresh(observation, now)) {
        report_admission(command, observation.garage, now, false, "bus_stale", target_200);
        return false;
    }
    if (!command_feedback_valid(observation.garage, now) ||
        (command != DoorCommand::Open && command != DoorCommand::Close &&
         command != DoorCommand::Stop && command != DoorCommand::Position)) {
        report_admission(command, observation.garage, now, false, "feedback", target_200);
        return false;
    }
    if (command == DoorCommand::Position &&
        (target_200 > 200 || !position_fresh(observation.garage, now, bus_max_age_us))) {
        report_admission(command, observation.garage, now, false, "feedback", target_200);
        return false;
    }
    const bool closing_direction =
        command == DoorCommand::Close ||
        (command == DoorCommand::Position && target_200 < observation.garage.position_200);
    if (closing_direction && observation.garage.obstruction_valid &&
        observation.garage.obstruction_detected) {
        report_admission(command, observation.garage, now, false, "obstruction", target_200);
        return false;
    }
    uint32_t    sequence{};
    bool        queued = false;
    const char* reason = "queue";
    {
        // Revision, Stop priority and publication have one linearization point.
        // No queue API runs inside a port critical section. Producers wait at
        // most 20 ms; the worker always uses a zero-time take above.
        AdmissionLock lock(pdMS_TO_TICKS(20));
        const auto    admitted_now = static_cast<uint64_t>(esp_timer_get_time());
        Intent        intent{};
        if (!lock)
            reason = "admission_busy";
        else if (epoch != admission_epoch.load() || commands_inhibited())
            reason = "ownership";
        else if (admitted_now < now || admitted_now - now >= GarageCommands::lifetime_us ||
                 !bus_contact_fresh(observation, admitted_now) ||
                 !command_feedback_valid(observation.garage, admitted_now) ||
                 (command == DoorCommand::Position &&
                  !position_fresh(observation.garage, admitted_now, bus_max_age_us)))
            reason = "feedback";
        else if (command != DoorCommand::Stop && xQueuePeek(stops, &intent, 0) == pdTRUE &&
                 intent.epoch == epoch)
            reason = "stop_pending";
        else {
            sequence = door_revision.fetch_add(1) + 1;
            if (!sequence) sequence = door_revision.fetch_add(1) + 1;
            intent = {now + GarageCommands::lifetime_us,
                      admission_ticks,
                      sequence,
                      epoch,
                      observation.door_fault_sequence,
                      command,
                      observation.garage.actuator_error,
                      target_200};
            queued =
                xQueueOverwrite(command == DoorCommand::Stop ? stops : goals, &intent) == pdTRUE;
        }
    }
    if (queued && revision) *revision = sequence;
    report_admission(command, observation.garage, now, queued, queued ? nullptr : reason,
                     target_200);
    return queued;
}
} // namespace
bool submit_door_command(DoorCommand command, uint32_t* revision) {
    if (command == DoorCommand::Position) return false;
    return queue_door_request(command, revision);
}
bool submit_door_target(bool open, uint32_t* revision) {
    return queue_door_request(open ? DoorCommand::Open : DoorCommand::Close, revision);
}
bool submit_door_position(uint8_t target_200, uint32_t* revision) {
    if (target_200 > 200) return false;
    if (target_200 <= DoorTarget::endpoint_snap_200) return submit_door_target(false, revision);
    if (target_200 >= 200 - DoorTarget::endpoint_snap_200)
        return submit_door_target(true, revision);
    return queue_door_request(DoorCommand::Position, revision, target_200);
}
namespace {
bool request_light(bool on, bool toggle, uint64_t expires_us, uint64_t* revision) {
    const auto epoch       = admission_epoch.load();
    const auto observation = read_hcp_observation();
    const auto now         = static_cast<uint64_t>(esp_timer_get_time());
    if (commands_inhibited()) {
        diagnostics::print("HCP_CMD command=light_%s accepted=0 reason=inhibited\n",
                           on ? "on" : "off");
        return false;
    }
    if (!bus_task || !bus_contact_fresh(observation, now) ||
        !observation_fresh(observation.garage.light_valid, observation.garage.last_light_us, now,
                           bus_max_age_us)) {
        diagnostics::print("HCP_CMD command=light_%s accepted=0 reason=unavailable\n",
                           on ? "on" : "off");
        return false;
    }
    if (!expires_us) expires_us = now + GarageCommands::light_lifetime_us;
    if (expires_us <= now || expires_us - now > GarageCommands::light_lifetime_us) {
        diagnostics::print("HCP_CMD command=light_%s accepted=0 reason=deadline\n",
                           on ? "on" : "off");
        return false;
    }
    uint64_t accepted_revision{};
    portENTER_CRITICAL(&light_mux);
    const bool allowed = epoch == admission_epoch.load() && !commands_inhibited();
    if (allowed) {
        const auto previous = light_target.status();
        if (toggle) on = !(previous.pending ? previous.target : observation.garage.light_on);
        accepted_revision = light_target.request(on, now, expires_us, epoch);
    }
    portEXIT_CRITICAL(&light_mux);
    if (revision) *revision = accepted_revision;
    diagnostics::print("HCP_LIGHT_REQUEST on=%u accepted=%u revision=%llu\n", on ? 1U : 0U,
                       allowed ? 1U : 0U, static_cast<unsigned long long>(accepted_revision));
    return allowed;
}
} // namespace
bool submit_light_command(bool on, uint64_t expires_us, uint64_t* revision) {
    return request_light(on, false, expires_us, revision);
}
bool toggle_light_command(uint64_t* revision) { return request_light(false, true, 0, revision); }
LightControlStatus read_light_control_status() {
    portENTER_CRITICAL(&light_mux);
    auto result = light_target.status();
    portEXIT_CRITICAL(&light_mux);
    if (commands_inhibited()) result.pending = false;
    return result;
}
GarageObservation read_hcp_observation() {
    GarageObservation observation{};
    if (snapshots != nullptr) (void)xQueuePeek(snapshots, &observation, 0);
    const auto current_revision = door_revision.load();
    if (observation.door_receipt.revision != current_revision) observation.door_receipt = {};
    if (observation.door_control.pending && observation.door_control.revision != current_revision)
        observation.door_control = {};
    return observation;
}
} // namespace supramatic
