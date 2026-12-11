#include "hcp_bus_esp32.hpp"
#include "logic/hcp_rtu.hpp"
#include "logic/homekit_mapping.hpp"
#ifdef SUPRAMATIC_HCP_ULP
#include "hcp_ulp.hpp"
#include "logic/door_target.hpp"
#endif
#include "driver/uart.h"
#include "driver/gpio.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>

struct FakeQueue {
    bool     full{};
    size_t   item_size{};
    uint8_t  bytes[1024]{};
    uint32_t value{};
};
namespace {
FakeQueue      ready_queue, event_queue, snapshot_queue, goal_queue, stop_queue;
unsigned       command_queue_creations{};
TaskFunction_t worker{};
bool           delayed{}, create_failure{}, uart_failure{}, snapshot_failure{};
unsigned       event_reads{};
int64_t        clock_us{};
bool           input_sent{}, ota_scenario{}, status_sent{}, stop_preserves_light{};
unsigned       uart_replies{}, queue_resets{};
uint8_t        feedback[23] = {0, 0x10, 0x9D, 0x31, 0, 7, 14, 0, 0, 0, 0, 0x40,
                               0, 0,    0,    0,    0, 0, 0,  0, 0, 0, 0};
unsigned       ready_writes{}, driver_installs{}, idle_sets{};
#ifdef SUPRAMATIC_HCP_ULP
unsigned ulp_ticks{}, submissions{};
bool     submit_after_lease_loss{};
uint32_t obsolete_stop{}, next_goal{}, current_stop{};
uint64_t rtc_ticks = 1ULL << 36, goal_admission_ticks{}, stop_admission_ticks{}, reverse_ticks{};
bool     position_gap{};
uint32_t active_position{}, queued_position{}, fresh_position{};
uint64_t fresh_position_ticks{}, last_feedback_ticks{};

void advance_clocks(uint64_t elapsed_us) {
    clock_us += elapsed_us;
    rtc_ticks += elapsed_us * 151'500ULL / 1'000'000;
}
#endif
struct WorkerStopped {};
void execute_worker() {
    try {
        worker(nullptr);
        assert(false);
    } catch (const WorkerStopped&) {}
}
} // namespace
QueueHandle_t xQueueCreateStatic(UBaseType_t length, UBaseType_t item_size, uint8_t*,
                                 StaticQueue_t*) {
    assert(length == 1 && item_size <= sizeof(FakeQueue::bytes));
    if (item_size != sizeof(uint32_t) && item_size != sizeof(supramatic::GarageObservation)) {
        auto* q      = command_queue_creations++ % 2 == 0 ? &goal_queue : &stop_queue;
        q->item_size = item_size;
        return q;
    }
    auto* queue = item_size == sizeof(uint32_t) ? &ready_queue : &snapshot_queue;
    if (queue == &snapshot_queue && snapshot_failure) return nullptr;
    assert(item_size == sizeof(uint32_t) || item_size == sizeof(supramatic::GarageObservation));
    queue->item_size = item_size;
    return queue;
}
BaseType_t xQueueOverwrite(QueueHandle_t queue, const void* value) {
    assert(queue == &ready_queue || queue == &snapshot_queue || queue == &goal_queue ||
           queue == &stop_queue);
    std::memcpy(queue->bytes, value, queue->item_size);
    queue->full = true;
    if (queue == &ready_queue) {
        queue->value = *static_cast<const uint32_t*>(value);
        ++ready_writes;
    }
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t queue, void* value, TickType_t timeout) {
    if (queue == &event_queue) {
        ++event_reads;
        if (stop_preserves_light && event_reads == 2) {
            assert(supramatic::submit_light_command(true));
            clock_us += supramatic::LightTarget::debounce_us + 50'000;
            assert(supramatic::submit_door_command(supramatic::DoorCommand::Stop));
        }
        const unsigned limit = stop_preserves_light ? 4U : (ota_scenario ? 6U : 3U);
        if (event_reads <= limit) {
            if (event_reads == 1 || ((ota_scenario || stop_preserves_light) && event_reads == 3)) {
                auto* event = static_cast<uart_event_t*>(value);
                *event      = {UART_DATA, event_reads == 1 ? sizeof(feedback) : size_t{17}, true};
                return pdTRUE;
            }
            return pdFALSE;
        }
        throw WorkerStopped();
    }
    if (queue == &goal_queue || queue == &stop_queue) {
        assert(timeout == 0);
        if (!queue->full) return pdFALSE;
        std::memcpy(value, queue->bytes, queue->item_size);
        queue->full = false;
        return pdTRUE;
    }
    assert(queue == &ready_queue);
#ifdef SUPRAMATIC_HCP_ULP
    assert(timeout == 3000);
#else
    assert(timeout == 500);
#endif
    if (!queue->full) return pdFALSE;
    *static_cast<uint32_t*>(value) = queue->value;
    queue->full                    = false;
    return pdTRUE;
}
BaseType_t xQueueReset(QueueHandle_t q) {
    ++queue_resets;
    q->full = false;
    return pdTRUE;
}
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q) { return q->full ? 1 : 0; }
BaseType_t  xQueuePeek(QueueHandle_t queue, void* value, TickType_t timeout) {
    assert((queue == &snapshot_queue || queue == &stop_queue) && timeout == 0);
    if (!queue->full) return pdFALSE;
    std::memcpy(value, queue->bytes, queue->item_size);
    return pdTRUE;
}
TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t callback, const char*, uint32_t stack,
                                           void*, UBaseType_t priority, StackType_t*, StaticTask_t*,
                                           BaseType_t core) {
    assert(stack == 4096 && priority == 20 && core == 1);
    if (create_failure) return nullptr;
    worker = callback;
    if (ota_scenario) goal_queue.full = true; // an unsent goal must be discarded
    if (!delayed && !stop_preserves_light) execute_worker();
    return reinterpret_cast<TaskHandle_t>(1);
}
void vTaskDelete(TaskHandle_t handle) {
    assert(handle == nullptr);
    throw WorkerStopped();
}
UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t handle) {
    assert(handle == nullptr);
    return 1234;
}
#ifdef SUPRAMATIC_HCP_ULP
namespace supramatic {
namespace {
hcp::ContinuousResponder drive;
void                     position_broadcast(uint8_t position, bool fault, uint64_t now) {
    uint8_t frame[23] = {0, 0x10, 0x9d, 0x31, 0, 7, 14};
    hcp::put_u16(frame + 9, position);
    hcp::put_u16(frame + 11, 0x0100); // Opening.
    hcp::put_u16(frame + 19, fault ? 0x1000 : 0);
    hcp::append_crc(frame, sizeof(frame) - 2, sizeof(frame));
    assert(drive.process(frame, sizeof(frame), nullptr, 0, now) == 0);
    assert(drive.snapshot().actuator_error == fault);
}
} // namespace
uint64_t UlpHcpBus::motion_clock_ticks() { return rtc_ticks; }
uint64_t UlpHcpBus::motion_feedback_ticks() const { return last_feedback_ticks; }
bool     UlpHcpBus::start() { return true; }
bool     UlpHcpBus::poll(uint64_t now) {
    last_feedback_ticks = rtc_ticks;
    if (position_gap) {
        healthy_                      = true;
        constexpr uint8_t positions[] = {0, 72, 73, 75, 77, 78, 79};
        const auto        pos         = positions[ulp_ticks];
        if (ulp_ticks == 3 || ulp_ticks == 4) position_broadcast(pos - 1, true, now - 20'000);
        position_broadcast(pos, false, now);
        garage_                          = drive.snapshot();
        counters_                        = drive.counters();
        report_.garage.last_broadcast_us = ulp::ticks_to_us(last_feedback_ticks, 150'000);
        return false; // The HP observed only the latest full frame and retained its lease.
    }
    healthy_         = true;
    garage_.bus_seen = garage_.state_valid = garage_.actuator_error_valid = true;
    garage_.last_bus_us = garage_.last_state_us = garage_.last_error_us = now;
    garage_.raw_feedback_valid                                          = true;
    garage_.last_broadcast_us                                           = now;
    report_.garage.last_broadcast_us = ulp::ticks_to_us(rtc_ticks, 150'000);
    ++counters_.broadcasts;
    garage_.state           = ulp_ticks < 4 ? DoorState::Closed : DoorState::Opening;
    submit_after_lease_loss = ulp_ticks == 2;
    return submit_after_lease_loss;
}
void     UlpHcpBus::set_inhibited(bool value) { assert(!value); }
bool     UlpHcpBus::drained() const { return true; }
bool     UlpHcpBus::update_inhibit_confirmed(uint64_t) const { return true; }
bool     UlpHcpBus::reset_inhibit_confirmed(uint64_t) const { return true; }
void     UlpHcpBus::cancel_commands() {}
void     UlpHcpBus::cancel_motion() {}
void     UlpHcpBus::cancel_light() {}
uint16_t UlpHcpBus::take_last_action() { return 0; }
bool     UlpHcpBus::submit(DoorCommand command, uint64_t now, uint64_t expires,
                           uint64_t admission_ticks, uint64_t window_us) {
    assert(now < expires);
    assert(window_us == (position_gap ? GarageCommands::lifetime_us : 0));
    assert(admission_ticks < rtc_ticks); // Neither queue delay nor planner debounce can redate it.
    if (position_gap) {
        assert(ulp_ticks == 5 && command == DoorCommand::Stop);
        assert(admission_ticks == last_feedback_ticks && admission_ticks > fresh_position_ticks);
        assert(expires == now + window_us);
    } else if (ulp_ticks == 3) {
        assert(command == DoorCommand::OpenTarget && admission_ticks == goal_admission_ticks);
        assert(expires - now <= GarageCommands::lifetime_us - DoorTarget::debounce_us);
    } else {
        assert(command == DoorCommand::Stop);
        assert((ulp_ticks == 4 && admission_ticks == stop_admission_ticks) ||
                   (ulp_ticks == 5 && admission_ticks == reverse_ticks));
        assert(expires - now <= GarageCommands::lifetime_us - 20'000);
    }
    ++submissions;
    return true;
}
} // namespace supramatic
void position_step() {
    using namespace supramatic;
    advance_clocks(40'000);
    const auto obs = read_hcp_observation();
    switch (ulp_ticks) {
    case 1:
        break;
    case 2:
        assert(submit_door_position(80, &active_position));
        break;
    case 3:
        assert(obs.door_control.revision == active_position && obs.door_control.pending);
        break;
    case 4:
        assert(obs.door_receipt.revision == active_position && !obs.door_control.pending);
        assert(obs.door_receipt.state == DoorReceiptState::Unknown && submissions == 0);
        assert(submit_door_position(80, &queued_position)); // Next gap occurs before dequeue.
        break;
    case 5:
        assert(obs.door_receipt.revision == queued_position && !obs.door_control.pending);
        assert(obs.door_receipt.state == DoorReceiptState::Unknown && submissions == 0);
        fresh_position_ticks = rtc_ticks;
        assert(submit_door_position(80, &fresh_position));
        break;
    case 6:
        assert(obs.door_control.revision == fresh_position && submissions == 1);
        break;
    case 7:
        assert(submissions == 1);
        throw WorkerStopped();
    default:
        assert(false);
    }
}
void vTaskDelay(TickType_t ticks) {
    using namespace supramatic;
    assert(ticks == 1);
    ++ulp_ticks;
    if (position_gap) return position_step();
    switch (ulp_ticks) {
    case 1:
        break; // Let the worker publish its first valid observation.
    case 2:
        assert(submit_door_command(DoorCommand::Stop, &obsolete_stop));
        break;
    case 3: {
        const auto snapshot = read_hcp_observation();
        assert(snapshot.door_receipt.revision == 0); // No receipt yet for the new goal.
        assert(snapshot.door_control.revision != obsolete_stop);
        assert(!stop_queue.full && goal_queue.full && submissions == 0);
        advance_clocks(DoorTarget::debounce_us);
        break;
    }
    case 4:
        assert(submissions == 1 && read_hcp_observation().door_control.revision == next_goal);
        assert(submit_door_target(false));
        stop_admission_ticks = rtc_ticks;
        assert(submit_door_command(DoorCommand::Stop, &current_stop));
        assert(!submit_door_target(true)); // The Stop in this epoch still takes priority.
        advance_clocks(20'000);
        break;
    case 5:
        assert(!stop_queue.full && !goal_queue.full && submissions == 2);
        assert(read_hcp_observation().door_control.revision == current_stop);
        // A new Close target while the drive reports Opening also submits a Stop.
        reverse_ticks = rtc_ticks;
        assert(submit_door_target(false));
        advance_clocks(20'000);
        break;
    case 6:
        assert(submissions == 3 && !stop_queue.full && !goal_queue.full);
        throw WorkerStopped();
    default:
        assert(false);
    }
}
#else
void vTaskDelay(TickType_t) { assert(false); }
#endif
int64_t esp_timer_get_time() {
#ifdef SUPRAMATIC_HCP_ULP
    if (submit_after_lease_loss) {
        // Run the producer after the worker advances its epoch and before it dequeues the Stop.
        submit_after_lease_loss = false;
        goal_admission_ticks    = rtc_ticks;
        assert(stop_queue.full && supramatic::submit_door_target(true, &next_goal));
    }
    advance_clocks(2000);
    return clock_us;
#else
    return clock_us += 2000;
#endif
}
esp_err_t gpio_set_level(gpio_num_t gpio, int level) {
    assert(gpio == 6 && level == 1);
    ++idle_sets;
    return ESP_OK;
}
esp_err_t gpio_set_direction(gpio_num_t gpio, int direction) {
    assert(gpio == 6 && direction == GPIO_MODE_OUTPUT);
    return ESP_OK;
}
esp_err_t uart_param_config(uart_port_t port, const uart_config_t* c) {
    assert(port == 1 && c->baud_rate == 57600 && c->parity == UART_PARITY_EVEN &&
           c->data_bits == UART_DATA_8_BITS && c->stop_bits == UART_STOP_BITS_1 &&
           c->flow_ctrl == UART_HW_FLOWCTRL_DISABLE);
    return uart_failure ? ESP_FAIL : ESP_OK;
}
esp_err_t uart_set_pin(uart_port_t p, int tx, int rx, int rts, int cts) {
    assert(p == 1 && tx == 6 && rx == 5 && rts == UART_PIN_NO_CHANGE && cts == UART_PIN_NO_CHANGE);
    return ESP_OK;
}
esp_err_t uart_driver_install(uart_port_t, int rx, int tx, int events, QueueHandle_t* queue,
                              int flags) {
    assert(rx == 1024 && tx == 0 && events == 16 && flags == 0);
    ++driver_installs;
    *queue = &event_queue;
    return ESP_OK;
}
esp_err_t uart_set_rx_timeout(uart_port_t, uint8_t count) {
    assert(count == 10);
    return ESP_OK;
}
void      uart_set_always_rx_timeout(uart_port_t, bool on) { assert(on); }
esp_err_t uart_wait_tx_done(uart_port_t, TickType_t) { return ESP_OK; }
esp_err_t uart_flush_input(uart_port_t) { return ESP_OK; }
int       uart_read_bytes(uart_port_t, void* out, uint32_t capacity, uint32_t timeout) {
    assert(timeout == 0 && capacity >= (input_sent ? 17 : sizeof(feedback)));
    if (input_sent) {
        if ((!ota_scenario && !stop_preserves_light) || status_sent || event_reads < 3) return 0;
        uint8_t poll[] = {2, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0, 2, 4, 0x10, 3, 0, 0, 0, 0};
        supramatic::hcp::append_crc(poll, sizeof(poll) - 2, sizeof(poll));
        std::memcpy(out, poll, sizeof(poll));
        status_sent = true;
        return sizeof(poll);
    }
    input_sent = true;
    supramatic::hcp::append_crc(feedback, sizeof(feedback) - 2, sizeof(feedback));
    std::memcpy(out, feedback, sizeof(feedback));
    return sizeof(feedback);
}
int uart_write_bytes(uart_port_t, const void* bytes, size_t n) {
    assert((ota_scenario || stop_preserves_light) && n == 21);
    const auto* p = static_cast<const uint8_t*>(bytes);
    assert(p[0] == 2 && p[1] == 0x17 && supramatic::hcp::crc_valid(p, n));
    if (ota_scenario)
        assert(supramatic::hcp::get_u16(p + 7) == 0); // neutral, never a pending motion pulse
    else if (stop_preserves_light)
        assert(supramatic::hcp::get_u16(p + 7) == 0x0800 &&
               supramatic::hcp::get_u16(p + 9) == 0x0200); // light pulse preserved
    ++uart_replies;
    return static_cast<int>(n);
}
#ifdef SUPRAMATIC_PROFILE_HOMEKIT
namespace supramatic::syslog {
bool configured() { return false; }
} // namespace supramatic::syslog
namespace supramatic::ota {
bool busy() { return ota_scenario; }
bool recovery_inhibits_motion() { return false; }
} // namespace supramatic::ota
namespace supramatic::hap_backend {
std::atomic<bool> storage_fault{};
}
namespace supramatic::diagnostics {
// The worker's bounded command trail is not under test here; collect it instead of printing.
unsigned command_lines{};
int      print(const char*, ...) {
    ++command_lines;
    return 0;
}
} // namespace supramatic::diagnostics
#endif
int main(int argc, char** argv) {
    assert(argc == 2);
    assert(!supramatic::read_hcp_observation().responder_ready);
#ifdef SUPRAMATIC_HCP_ULP
    position_gap = std::strcmp(argv[1], "position_gap") == 0;
    assert(position_gap || std::strcmp(argv[1], "stop_epoch") == 0);
    delayed = true;
    assert(!supramatic::start_hcp_responder());
    execute_worker();
    if (position_gap) {
        assert(ulp_ticks == 7 && active_position < queued_position &&
               queued_position < fresh_position);
        std::puts("Production ULP worker: missed fault feedback retires active and queued position "
                  "goals");
    } else {
        assert(ulp_ticks == 6 && obsolete_stop < next_goal && next_goal < current_stop);
        std::puts(
            "Production ULP worker: Stop priority and original RTC admission survive queueing");
    }
    return 0;
#endif
    snapshot_failure                          = std::strcmp(argv[1], "snapshot_failure") == 0;
    delayed                                   = std::strcmp(argv[1], "delayed") == 0;
    create_failure                            = std::strcmp(argv[1], "create_failure") == 0;
    uart_failure                              = std::strcmp(argv[1], "uart_failure") == 0;
    ota_scenario                              = std::strcmp(argv[1], "ota") == 0;
    stop_preserves_light                      = std::strcmp(argv[1], "stop_preserves_light") == 0;
    supramatic_fake::semaphore_create_failure = std::strcmp(argv[1], "admission_failure") == 0;
    const bool started                        = supramatic::start_hcp_responder();
    if (delayed || stop_preserves_light) {
        assert(!started && ready_writes == 0);
        // Wait until bus_task is published before admitting light/stop intents.
        execute_worker();
        assert(ready_writes == 1 && ready_queue.value == 1 && driver_installs == 1);
    } else if (create_failure || snapshot_failure || supramatic_fake::semaphore_create_failure) {
        assert(!started && ready_writes == 0 && idle_sets == 0);
        if (supramatic_fake::semaphore_create_failure)
            assert(!worker && driver_installs == 0 && uart_replies == 0);
        assert(supramatic::confirm_door_inhibit(0));
    } else if (uart_failure) {
        assert(!started && ready_writes == 1 && ready_queue.value == 2 && driver_installs == 0);
        assert(supramatic::confirm_door_inhibit(0));
    } else {
        assert(std::strcmp(argv[1], "success") == 0 || ota_scenario);
        assert(started && ready_writes == 1 && driver_installs == 1);
        assert(!supramatic::start_hcp_responder()); // no second owner
    }
    if (started || delayed || stop_preserves_light) {
        const auto copy = supramatic::read_hcp_observation();
        assert(copy.responder_ready && copy.garage.state_valid);
        assert(copy.counters.broadcasts == 1);
        assert(copy.transport.rx_bytes ==
               sizeof(feedback) + ((ota_scenario || stop_preserves_light) ? 17 : 0));
        if (stop_preserves_light) {
            assert(copy.counters.status_polls == 1 && uart_replies == 1);
        }
        if (ota_scenario) {
            assert(copy.counters.status_polls == 1 && uart_replies == 1 && queue_resets >= 2);
            assert(!goal_queue.full &&
                   !supramatic::submit_door_command(supramatic::DoorCommand::Open));
        }
        assert(copy.stack_free_bytes == 1234);
        assert(copy.garage.state == supramatic::DoorState::Closed);
        const auto values = supramatic::homekit::garage_values(copy, copy.published_us);
        assert(values.current.available && values.current.value == 1);
        assert(values.target.available && values.target.value == 1);
        assert(!copy.garage.obstruction_valid); // No independent HCP sensor was invented.
        assert(values.obstruction.available && values.obstruction.value == 0);
        assert(values.obstruction_source ==
               supramatic::homekit::ObstructionSource::DriveFaultProxy);
        assert(supramatic::read_hcp_observation().responder_ready); // peek, not consume
    }
    std::printf("Production HCP startup: %s passed\n", argv[1]);
}
