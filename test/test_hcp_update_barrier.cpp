// SPDX-License-Identifier: MIT
// Run the production Core-1 owner and producer APIs on separate threads. All UART I/O is fake.
#include "hcp_bus_esp32.hpp"
#include "logic/hcp_rtu.hpp"
#include "hap_backend.hpp"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
using namespace supramatic;
using namespace std::chrono_literals;
struct FakeQueue {
    std::mutex                       mutex;
    std::condition_variable          changed;
    size_t                           item_size{};
    std::deque<std::vector<uint8_t>> values;
};
namespace {
FakeQueue             queues[5], events;
unsigned              queue_count{};
std::atomic<bool>     stopping{}, update_busy{}, read_blocked{}, read_entered{}, tx_blocked{};
std::atomic<bool>     producer_blocked{}, producer_entered{};
thread_local bool     delayed_producer{}, on_worker{};
std::atomic<bool>     pause_after_now{}, paused_after_now{};
std::atomic<bool>     block_receipt_tx{};
std::atomic<bool>     publish_during_peek{};
std::atomic<unsigned> pause_announcements{};
std::atomic<uint64_t> clock_offset{};
std::thread           worker;
std::mutex            wire_mutex;
std::deque<uint8_t>   incoming;
std::vector<uint16_t> actions;
struct Stopped {};
const auto boot = std::chrono::steady_clock::now();
void       wait_until(const std::function<bool()>& predicate, const char* stage = "bus fixture") {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::fprintf(stderr, "Timed out: %s\n", stage);
            assert(false);
        }
        std::this_thread::sleep_for(1ms);
    }
}
void feed(std::initializer_list<uint8_t> bytes) {
    std::vector<uint8_t> frame(bytes);
    frame.resize(frame.size() + 2);
    hcp::append_crc(frame.data(), frame.size() - 2, frame.size());
    {
        std::lock_guard<std::mutex> lock(wire_mutex);
        incoming.insert(incoming.end(), frame.begin(), frame.end());
    }
    const uart_event_t   event{UART_DATA, frame.size(), true};
    std::vector<uint8_t> raw(sizeof(event));
    std::memcpy(raw.data(), &event, sizeof(event));
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        events.values.push_back(raw);
    }
    events.changed.notify_all();
}
void closed_feedback() {
    const auto previous = read_hcp_observation().counters.broadcasts;
    feed({0, 0x10, 0x9d, 0x31, 0, 7, 14, 0, 0, 0, 0, 0x40, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    wait_until([&] { return read_hcp_observation().counters.broadcasts > previous; });
}
void door_pos_feedback(uint16_t state, uint8_t pos_200, uint16_t flags = 0) {
    const auto previous = read_hcp_observation().counters.broadcasts;
    feed({0,
          0x10,
          0x9d,
          0x31,
          0,
          7,
          14,
          0,
          0,
          0,
          pos_200,
          static_cast<uint8_t>(state >> 8),
          static_cast<uint8_t>(state),
          0,
          0,
          0,
          0,
          0,
          0,
          static_cast<uint8_t>(flags >> 8),
          static_cast<uint8_t>(flags)});
    wait_until([&] { return read_hcp_observation().counters.broadcasts > previous; });
}
void door_feedback(uint16_t state, uint16_t flags = 0) { door_pos_feedback(state, 0, flags); }
void advance_clock(uint64_t us) {
    clock_offset.fetch_add(us);
    const auto now = static_cast<uint64_t>(esp_timer_get_time());
    wait_until([&] { return read_hcp_observation().published_us >= now; });
}
void   status_poll() { feed({2, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0, 2, 4, 0x10, 3, 0, 0}); }
size_t pulses() {
    std::lock_guard<std::mutex> lock(wire_mutex);
    return std::count_if(actions.begin(), actions.end(), [](uint16_t v) { return v != 0; });
}
} // namespace
QueueHandle_t xQueueCreateStatic(UBaseType_t length, UBaseType_t bytes, uint8_t*, StaticQueue_t*) {
    assert(length == 1 && queue_count < 5);
    auto* queue      = &queues[queue_count++];
    queue->item_size = bytes;
    return queue;
}
BaseType_t xQueueOverwrite(QueueHandle_t q, const void* data) {
    if (q == &queues[2] && producer_blocked.load() && delayed_producer) {
        producer_entered.store(true);
        while (producer_blocked.load()) std::this_thread::sleep_for(1ms);
    }
    std::lock_guard<std::mutex> lock(q->mutex);
    std::vector<uint8_t>        bytes(q->item_size);
    std::memcpy(bytes.data(), data, bytes.size());
    q->values.clear();
    q->values.push_back(bytes);
    q->changed.notify_all();
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void* data, TickType_t timeout) {
    if (stopping.load()) throw Stopped{};
    std::unique_lock<std::mutex> lock(q->mutex);
    if (q->values.empty() && timeout) q->changed.wait_for(lock, std::chrono::milliseconds(timeout));
    if (q->values.empty()) return pdFALSE;
    std::memcpy(data, q->values.front().data(), q->values.front().size());
    q->values.pop_front();
    return pdTRUE;
}
BaseType_t xQueuePeek(QueueHandle_t q, void* data, TickType_t) {
    std::lock_guard<std::mutex> lock(q->mutex);
    if (q->values.empty()) return pdFALSE;
    std::memcpy(data, q->values.front().data(), q->values.front().size());
    if (q == &queues[1] && publish_during_peek.exchange(false)) {
        // Simulate a fresh worker publication while the producer reads its mailbox.
        // A clock sampled before this read would reject that valid newer receipt.
        clock_offset.fetch_add(100);
        static_cast<GarageObservation*>(data)->published_us = esp_timer_get_time();
    }
    return pdTRUE;
}
BaseType_t xQueueReset(QueueHandle_t q) {
    std::lock_guard<std::mutex> lock(q->mutex);
    q->values.clear();
    return pdTRUE;
}
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q) {
    std::lock_guard<std::mutex> lock(q->mutex);
    return q->values.size();
}
TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t entry, const char*, uint32_t, void*,
                                           UBaseType_t, StackType_t*, StaticTask_t*, BaseType_t) {
    worker = std::thread([=] {
        on_worker = true;
        try {
            entry(nullptr);
        } catch (const Stopped&) {}
    });
    return reinterpret_cast<void*>(1);
}
void vTaskDelete(TaskHandle_t) { throw Stopped{}; }
void vTaskDelay(TickType_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t) { return 2048; }
int64_t     esp_timer_get_time() {
    return 1000000 + clock_offset.load() +
           std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() -
                                                                     boot)
               .count();
}
esp_err_t gpio_set_level(gpio_num_t, int) { return ESP_OK; }
esp_err_t gpio_set_direction(gpio_num_t, int) { return ESP_OK; }
esp_err_t uart_param_config(uart_port_t, const uart_config_t*) { return ESP_OK; }
esp_err_t uart_set_pin(uart_port_t, int, int, int, int) { return ESP_OK; }
esp_err_t uart_driver_install(uart_port_t, int, int, int, QueueHandle_t* out, int) {
    *out = &events;
    return ESP_OK;
}
esp_err_t uart_set_rx_timeout(uart_port_t, uint8_t) { return ESP_OK; }
void      uart_set_always_rx_timeout(uart_port_t, bool) {}
esp_err_t uart_flush_input(uart_port_t) {
    std::lock_guard<std::mutex> lock(wire_mutex);
    incoming.clear();
    return ESP_OK;
}
esp_err_t uart_wait_tx_done(uart_port_t, TickType_t) {
    return tx_blocked.load() ? ESP_FAIL : ESP_OK;
}
int uart_read_bytes(uart_port_t, void* out, uint32_t capacity, uint32_t) {
    if (read_blocked.load()) {
        read_entered.store(true);
        while (read_blocked.load()) std::this_thread::sleep_for(1ms);
    }
    std::lock_guard<std::mutex> lock(wire_mutex);
    const auto                  count = std::min<size_t>(capacity, incoming.size());
    for (size_t i = 0; i < count; ++i) {
        static_cast<uint8_t*>(out)[i] = incoming.front();
        incoming.pop_front();
    }
    return count;
}
int uart_write_bytes(uart_port_t, const void* data, size_t bytes) {
    const auto* p = static_cast<const uint8_t*>(data);
    assert((bytes == 21 || bytes == 9) && hcp::crc_valid(p, bytes));
    std::lock_guard<std::mutex> lock(wire_mutex);
    if (p[6] == 0x29) ++pause_announcements;
    if (p[6] == 0xfd && block_receipt_tx.load()) tx_blocked.store(true);
    actions.push_back(bytes == 21 && p[6] == 1 ? hcp::get_u16(p + 7) : 0);
    return bytes;
}
namespace supramatic::syslog {
bool configured() { return false; }
} // namespace supramatic::syslog
namespace supramatic::ota {
bool recovery_inhibits_motion() { return false; }
bool busy() {
    if (on_worker && pause_after_now.load()) {
        paused_after_now.store(true);
        while (pause_after_now.load()) std::this_thread::sleep_for(1ms);
    }
    return update_busy.load();
}
} // namespace supramatic::ota
namespace supramatic::hap_backend {
std::atomic<bool> storage_fault{};
}
int main() {
    assert(start_hcp_responder());
    closed_feedback();
    publish_during_peek.store(true);
    assert(submit_light_command(true, esp_timer_get_time() + 1000000));
    assert(!publish_during_peek.load());
    cancel_light_command(); // Retire this unsent fixture request before motion tests.
    assert(!submit_light_command(true, esp_timer_get_time() - 1));
    assert(!submit_light_command(true, esp_timer_get_time() + 4000000));
    assert(submit_door_command(DoorCommand::Open));
    advance_clock(350000); // Target debounce completed before the controlled in-flight poll.
    read_blocked.store(true);
    status_poll();
    wait_until([] { return read_entered.load(); });
    // Request inhibition AFTER the worker's admission check, BEFORE its UART processing.
    tx_blocked.store(true);
    auto barrier = std::async(std::launch::async, [] { return acquire_update_inhibit(); });
    assert(barrier.wait_for(10ms) == std::future_status::timeout);
    read_blocked.store(false);
    wait_until([] { return pulses() == 1; }); // This earlier pulse precedes acknowledgement.
    assert(barrier.wait_for(10ms) == std::future_status::timeout); // TX drain still unacknowledged.
    tx_blocked.store(false);
    assert(barrier.get());
    update_busy.store(true);
    assert(!submit_door_command(DoorCommand::Open));
    status_poll();
    std::this_thread::sleep_for(10ms);
    assert(pulses() == 1); // Every reply after acknowledgement is neutral.
    update_busy.store(false);
    release_update_inhibit();
    std::this_thread::sleep_for(10ms);
    clock_offset.fetch_add(3000000);
    closed_feedback();
    // A producer paused after its check may enqueue only after an entire rejected update.
    producer_blocked.store(true);
    auto old_producer = std::async(std::launch::async, [] {
        delayed_producer = true;
        return submit_door_command(DoorCommand::Open);
    });
    wait_until([] { return producer_entered.load(); });
    assert(!acquire_update_inhibit()); // A producer still owns admission; no drain ACK is valid.
    release_update_inhibit();
    producer_blocked.store(false);
    assert(old_producer.get());
    status_poll();
    std::this_thread::sleep_for(10ms);
    assert(pulses() == 1); // Admission epoch rejects the stale producer after release.
    // Cancel an older light target while a newer intent is waiting in the mailbox.
    read_entered.store(false);
    read_blocked.store(true);
    status_poll();
    wait_until([] { return read_entered.load(); });
    assert(submit_light_command(true));
    cancel_light_command();
    assert(submit_light_command(true));
    read_blocked.store(false);
    std::this_thread::sleep_for(230ms); // Shared owner waits for the 200 ms quiet interval.
    status_poll();
    wait_until([] { return pulses() == 2; });
    {
        std::lock_guard<std::mutex> lock(wire_mutex);
        assert(actions.back() == 0x0800);
    }
    closed_feedback();
    assert(acquire_update_inhibit());
    auto pause = std::async(std::launch::async, [] { return acquire_hcp_pause(); });
    wait_until([] { return read_hcp_observation().transport.pause.active; });
    feed({2, 0x17, 0x9c, 0xb9, 0, 2, 0x9c, 0x41, 0, 3, 6, 0x11, 4, 0x19, 0, 2, 0});
    wait_until(
        [] { return read_hcp_observation().transport.pause.rejected_acknowledgements == 1; });
    assert(!hcp_pause_valid()); // Old/unsolicited receipt before our announcement.
    status_poll();
    wait_until([] { return pause_announcements.load() == 1; });
    feed({2, 0x17, 0x9c, 0xb9, 0, 2, 0x9c, 0x41, 0, 3, 6, 0x12, 4, 0x19, 0, 3, 0});
    wait_until(
        [] { return read_hcp_observation().transport.pause.rejected_acknowledgements == 2; });
    assert(!hcp_pause_valid());
    block_receipt_tx.store(true);
    feed({2, 0x17, 0x9c, 0xb9, 0, 2, 0x9c, 0x41, 0, 3, 6, 0x13, 4, 0x19, 0, 2, 0});
    wait_until([] { return tx_blocked.load(); });
    assert(pause.wait_for(10ms) == std::future_status::timeout);
    assert(!hcp_pause_valid()); // A generated ACK response is insufficient until TX drains.
    tx_blocked.store(false);
    block_receipt_tx.store(false);
    assert(pause.get() && hcp_pause_valid());
    const uart_event_t parity{UART_PARITY_ERR, 0, false};
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        std::vector<uint8_t>        raw(sizeof(parity));
        std::memcpy(raw.data(), &parity, sizeof(parity));
        events.values.push_back(raw);
        events.changed.notify_all();
    }
    wait_until([] { return read_hcp_observation().transport.pause.transport_fault; });
    assert(!hcp_pause_valid());
    release_update_inhibit();
    std::this_thread::sleep_for(10ms);
    status_poll(); // End the invalid UART fragment before feeding new validated feedback.
    std::this_thread::sleep_for(10ms);
    closed_feedback();
    assert(acquire_update_inhibit());
    pause = std::async(std::launch::async, [] { return acquire_hcp_pause(); });
    wait_until([] {
        const auto report = read_hcp_observation().transport.pause;
        return report.active && !report.transport_fault && !report.confirmed;
    });
    status_poll();
    wait_until([] { return pause_announcements.load() == 2; });
    assert(!pause.get() && !hcp_pause_valid()); // No automatic retry after the deadline.
    assert(read_hcp_observation().transport.pause.timed_out);
    release_update_inhibit();
    std::this_thread::sleep_for(10ms);
    status_poll();
    std::this_thread::sleep_for(10ms);
    assert(pulses() == 2 && pause_announcements.load() == 2);
    // Execute the real HP target planner -> UART responder, with original deadlines.
    clock_offset.fetch_add(3000000);
    door_feedback(0x0100);
    uint32_t revision{};
    assert(submit_door_target(false, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    assert(read_hcp_observation().door_receipt.revision == revision);
    assert(read_hcp_observation().door_receipt.state == DoorReceiptState::Planning);
    status_poll();
    wait_until([] { return pulses() == 3; });
    {
        std::lock_guard<std::mutex> lock(wire_mutex);
        assert(actions.back() == 0x0140);
    }
    // The worker must see the emitted pulse before the new stopped broadcast.
    std::this_thread::sleep_for(10ms);
    door_feedback(0);
    std::this_thread::sleep_for(10ms);
    advance_clock(700000);
    assert(submit_door_target(true, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    advance_clock(100000);
    assert(submit_door_target(false, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    advance_clock(200000);
    status_poll();
    std::this_thread::sleep_for(10ms);
    assert(pulses() == 3); // Minimum rest and quiet time cannot be shortened by newer targets.
    advance_clock(150000);
    door_feedback(0);
    status_poll();
    wait_until([] { return pulses() == 4; });
    wait_until([&] {
        const auto receipt = read_hcp_observation().door_receipt;
        return receipt.revision == revision && receipt.state == DoorReceiptState::Staged;
    });
    {
        std::lock_guard<std::mutex> lock(wire_mutex);
        assert(actions.back() == 0x0120);
    }
    door_feedback(0x0200);
    wait_until([] { return !read_hcp_observation().door_control.pending; });
    assert(read_hcp_observation().door_receipt.state == DoorReceiptState::DirectionObserved);
    status_poll();
    std::this_thread::sleep_for(10ms);
    assert(pulses() == 4); // No automatic repeat after matching movement.
    // An explicit Stop always cancels a continuation, even while it is settling.
    advance_clock(600000);
    door_feedback(0x0200);
    assert(submit_door_target(true, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    status_poll();
    wait_until([] { return pulses() == 5; });
    std::this_thread::sleep_for(10ms);
    door_feedback(0);
    assert(submit_door_command(DoorCommand::Stop));
    wait_until([] { return !read_hcp_observation().door_control.pending; });
    advance_clock(1200000);
    door_feedback(0);
    status_poll();
    std::this_thread::sleep_for(10ms);
    assert(pulses() == 5);
    // A new drive fault cancels the parent goal, independently from HAP presentation.
    advance_clock(3000000);
    door_feedback(0x0100);
    assert(submit_door_target(false, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    status_poll();
    wait_until([] { return pulses() == 6; });
    std::this_thread::sleep_for(10ms);
    door_feedback(0, 0x1000);
    wait_until([] { return !read_hcp_observation().door_control.pending; });
    advance_clock(1100000);
    door_feedback(0, 0x1000);
    status_poll();
    std::this_thread::sleep_for(10ms);
    assert(pulses() == 6);
    // Only a NEW explicit request can recover the still-asserted diagnostic fault.
    assert(submit_door_target(true, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    advance_clock(350000);
    status_poll();
    wait_until([] { return pulses() == 7; });
    {
        std::lock_guard<std::mutex> lock(wire_mutex);
        assert(actions.back() == 0x0110);
    }
    door_feedback(0x0100, 0x1000);
    wait_until([] { return !read_hcp_observation().door_control.pending; });
    // An external opposite movement cancels a queued planner target. The
    // already queued low-level direction must not survive as a later Stop.
    advance_clock(3000000);
    closed_feedback();
    assert(submit_door_target(true, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    advance_clock(350000); // Direction queued, but no matching status poll yet.
    door_feedback(0x0200); // External/local close supersedes our unsent Open.
    wait_until([] { return !read_hcp_observation().door_control.pending; });
    for (unsigned i = 0; i < 2; ++i) {
        const auto before = read_hcp_observation().counters.status_polls;
        status_poll();
        wait_until([&] { return read_hcp_observation().counters.status_polls > before; });
        advance_clock(100000);
    }
    assert(pulses() == 7); // Cancelling the planner must retire the bus intent too.
    // A locally reached goal also retires an unsent bus direction. Later local
    // movement must not turn that completed request into another Stop.
    advance_clock(3000000);
    closed_feedback();
    assert(submit_door_target(true, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    advance_clock(350000);
    door_feedback(0x0100);
    wait_until([] { return !read_hcp_observation().door_control.pending; });
    door_feedback(0x0200);
    for (unsigned i = 0; i < 2; ++i) {
        const auto before = read_hcp_observation().counters.status_polls;
        status_poll();
        wait_until([&] { return read_hcp_observation().counters.status_polls > before; });
        advance_clock(100000);
    }
    assert(pulses() == 7);
    // Concurrent producers must publish in their admitted revision order.
    // Pause the old producer after it reached the goal queue while the worker
    // is held outside command admission; allow the other producer to overtake.
    advance_clock(3000000);
    closed_feedback();
    read_entered.store(false);
    read_blocked.store(true);
    status_poll();
    wait_until([] { return read_entered.load(); });
    producer_entered.store(false);
    producer_blocked.store(true);
    uint32_t first_revision{}, second_revision{};
    auto     first = std::async(std::launch::async, [&] {
        delayed_producer = true;
        return submit_door_target(true, &first_revision);
    });
    wait_until([] { return producer_entered.load(); });
    auto second =
        std::async(std::launch::async, [&] { return submit_door_target(false, &second_revision); });
    (void)second.wait_for(5ms);
    producer_blocked.store(false);
    assert(first.get());
    const bool accepted_second   = second.get();
    const auto expected_revision = accepted_second ? second_revision : first_revision;
    assert(read_hcp_observation().door_receipt.revision == 0);
    read_blocked.store(false);
    wait_until([&] {
        const auto r = read_hcp_observation().door_control.revision;
        return r == first_revision || (accepted_second && r == second_revision);
    });
    assert(read_hcp_observation().door_control.revision == expected_revision);
    assert(read_hcp_observation().door_control.open == !accepted_second);
    assert(read_hcp_observation().door_receipt.revision == expected_revision);
    advance_clock(3000000);
    closed_feedback();
    pause_after_now.store(true);
    wait_until([] { return paused_after_now.load(); });
    assert(submit_door_target(true, &revision));
    pause_after_now.store(false);
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    assert(read_hcp_observation().door_control.pending);
    const auto before_new_goal = pulses();
    advance_clock(350000);
    status_poll();
    wait_until([&] { return pulses() == before_new_goal + 1; });

    // Percentage position admission: reject > 200, DoorCommand::Position, and stale position;
    // snap <= 6 to Close and >= 194 to Open; drive Position 66 through TargetObserved;
    // clear stale door_control on queued revision transition.
    assert(!submit_door_command(DoorCommand::Position, &revision));
    assert(!submit_door_position(201, &revision));
    advance_clock(2500000);
    closed_feedback();
    assert(submit_door_position(6, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    assert(!read_hcp_observation().door_control.has_position &&
           !read_hcp_observation().door_control.open);
    assert(read_hcp_observation().door_receipt.command == DoorCommand::Close);
    assert(submit_door_position(194, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    assert(!read_hcp_observation().door_control.has_position &&
           read_hcp_observation().door_control.open);
    assert(read_hcp_observation().door_receipt.command == DoorCommand::Open);

    // End-to-end bus_worker Position travel: 0x0110 -> TrackPosition -> 0x0140 -> TargetObserved.
    advance_clock(2500000);
    door_pos_feedback(0x4000, 0);
    assert(submit_door_position(66, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    assert(read_hcp_observation().door_control.pending);
    assert(read_hcp_observation().door_control.has_position);
    assert(read_hcp_observation().door_control.target_200 == 66);
    assert(read_hcp_observation().door_receipt.command == DoorCommand::Position);

    const auto before_pos_start = pulses();
    advance_clock(350000);
    status_poll();
    wait_until([&] { return pulses() == before_pos_start + 1; });
    assert(actions.back() == 0x0110);

    advance_clock(500000);
    door_pos_feedback(0x0100, 20);
    wait_until([&] {
        return read_hcp_observation().door_receipt.state == DoorReceiptState::DirectionObserved;
    });

    advance_clock(500000);
    door_pos_feedback(0x0100, 62);
    status_poll();
    wait_until([&] { return pulses() == before_pos_start + 2; });
    assert(actions.back() == 0x0140);

    advance_clock(300000);
    door_pos_feedback(0x0000, 66);
    wait_until([&] {
        return !read_hcp_observation().door_control.pending &&
               read_hcp_observation().door_receipt.state == DoorReceiptState::TargetObserved;
    });

    // End-to-end missed intermediate target: stopping outside tolerance reports Unknown
    // (never TargetObserved) and emits zero corrective pulses.
    advance_clock(2500000);
    door_pos_feedback(0x4000, 0);
    assert(submit_door_position(66, &revision));
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });
    const auto before_miss = pulses();
    advance_clock(350000);
    status_poll();
    wait_until([&] { return pulses() == before_miss + 1; });
    assert(actions.back() == 0x0110);
    advance_clock(500000);
    door_pos_feedback(0x0100, 62);
    status_poll();
    wait_until([&] { return pulses() == before_miss + 2; });
    assert(actions.back() == 0x0140);
    advance_clock(300000);
    door_pos_feedback(0x0000, 120); // Coasted far past 66 (outside deadband_200).
    wait_until([&] {
        return !read_hcp_observation().door_control.pending &&
               read_hcp_observation().door_receipt.state == DoorReceiptState::Unknown;
    });
    advance_clock(1500000);
    status_poll();
    assert(pulses() == before_miss + 2); // No automatic corrective motion.

    // Clear stale door_control while a newer queued revision is not yet published.
    pause_after_now.store(true);
    wait_until([] { return paused_after_now.load(); });
    assert(submit_door_position(120, &revision));
    const auto first_rev = revision;
    pause_after_now.store(false);
    wait_until([&] { return read_hcp_observation().door_control.revision == first_rev; });
    pause_after_now.store(true);
    wait_until([] { return paused_after_now.load(); });
    assert(submit_door_target(false, &revision));
    assert(read_hcp_observation().door_control.pending == false);
    assert(read_hcp_observation().door_receipt.revision == 0);
    pause_after_now.store(false);
    wait_until([&] { return read_hcp_observation().door_control.revision == revision; });

    // Stale position feedback (state fresh, position omitted) rejects submit_door_position.
    advance_clock(bus_max_age_us + 100'000);
    feed({0, 0x10, 0x9d, 0x31, 0, 7, 14, 0, 0, 0, 255, 0x40, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    wait_until([&] {
        const auto obs = read_hcp_observation();
        return state_fresh(obs.garage, static_cast<uint64_t>(esp_timer_get_time()),
                           bus_max_age_us) &&
               !obs.garage.position_valid;
    });
    assert(!submit_door_position(66, &revision));

    // Factory reset inhibition: active bus owner must acknowledge inhibition and retire
    // queued intents before confirm_door_inhibit() returns true.
    advance_clock(2500000);
    closed_feedback();
    pause_after_now.store(true);
    wait_until([] { return paused_after_now.load(); });
    assert(submit_door_target(true, &revision));
    const auto before_reset_inhibit = pulses();
    inhibit_door_commands();
    // While the worker is paused and has not retired the queued intent, confirmation stays false.
    assert(!confirm_door_inhibit(5));
    pause_after_now.store(false);
    assert(confirm_door_inhibit(200));
    advance_clock(500000);
    status_poll();
    assert(pulses() == before_reset_inhibit); // Retired intent never emitted a pulse.

    stopping.store(true);
    events.changed.notify_all();
    worker.join();
    std::puts("Production HCP owner: in-flight poll, TX-drain acknowledgement, neutral OTA and "
              "stale-producer exclusion passed");
}
