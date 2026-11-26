// SPDX-License-Identifier: AGPL-3.0-only
// Independent native UART neutral responder and USB trace, not product firmware.
#include "../../../main/board_profile.hpp"
#include "neutral.hpp"
#include "driver/uart.h"
#include "esp_app_desc.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <atomic>
#include <cstdio>
#include <cstring>

namespace {
constexpr uart_port_t port            = UART_NUM_1;
constexpr uint8_t     expected_mac[6] = {SUPRAMATIC_CAPTURE_MAC};
// The original hkiam parser uses a 4800-us idle boundary. At 57600 8E1,
// 26 symbols round this up to approximately 4965 us in the hardware receiver.
constexpr uint8_t  idle_symbols = 26;
constexpr unsigned trace_depth  = 128;
struct Record {
    uint64_t             observed_us{}, response_us{};
    uint32_t             sequence{}, fault{}, bytes{}, buffered_after{};
    uint8_t              rx[256]{};
    hcp_reference::Reply reply{};
    bool                 lost{}, sent{};
};
StaticQueue_t trace_storage{};
alignas(Record) uint8_t trace_bytes[trace_depth * sizeof(Record)];
QueueHandle_t      traces{}, events{};
TaskHandle_t       bus_handle{};
StaticTask_t       task_storage{};
constexpr unsigned bus_stack_bytes = 6144;
StackType_t        task_stack[bus_stack_bytes / sizeof(StackType_t)];
static_assert(sizeof(task_stack) == bus_stack_bytes);
std::atomic<uint32_t> records{}, drops{}, faults{}, replies{}, tx_errors{}, received_bytes{};
std::atomic<bool>     armed{};
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(supramatic::board::rx_gpio == 5 && supramatic::board::tx_gpio == 6);

void record(Record& row) {
    row.sequence = records.fetch_add(1) + 1;
    if (xQueueSend(traces, &row, 0) != pdTRUE) ++drops;
}
void bus_task(void*) {
    hcp_reference::Assembly frame;
    armed.store(true, std::memory_order_release);
    for (;;) {
        uart_event_t e{};
        if (xQueueReceive(events, &e, pdMS_TO_TICKS(100)) != pdTRUE) continue;
        if (e.type != UART_DATA) {
            ++faults;
            frame.lost = true;
            Record row;
            row.observed_us = esp_timer_get_time();
            row.fault       = e.type;
            row.lost        = true;
            record(row);
            if (e.type == UART_FIFO_OVF || e.type == UART_BUFFER_FULL) {
                (void)uart_flush_input(port);
                // Keep the tainted frame rejected through a later timeout.
            }
            continue;
        }
        const uint64_t observed  = esp_timer_get_time();
        size_t         remaining = e.size;
        while (remaining) {
            uint8_t      chunk[256];
            const size_t want = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
            const int    n    = uart_read_bytes(port, chunk, want, 0);
            if (n <= 0 || static_cast<size_t>(n) > want) {
                frame.lost = true;
                ++faults;
                break;
            }
            received_bytes.fetch_add(n);
            frame.append(chunk, static_cast<size_t>(n));
            remaining -= static_cast<size_t>(n);
        }
        if (!e.timeout_flag) continue;
        Record row;
        row.observed_us = observed;
        row.bytes       = frame.size;
        row.lost        = frame.lost;
        std::memcpy(row.rx, frame.bytes, frame.size);
        row.reply       = frame.finish();
        size_t buffered = 0;
        if (uart_get_buffered_data_len(port, &buffered) != ESP_OK) {
            row.lost = true;
            ++faults;
        }
        row.buffered_after = buffered;
        // Never answer an old timeout while newer data is already queued.
        if (row.reply.size && !row.lost && !buffered && !uxQueueMessagesWaiting(events)) {
            row.response_us = esp_timer_get_time();
            const int n     = uart_write_bytes(port, row.reply.bytes, row.reply.size);
            if (n == row.reply.size && uart_wait_tx_done(port, pdMS_TO_TICKS(10)) == ESP_OK) {
                row.sent = true;
                ++replies;
            } else {
                ++tx_errors; // No retry, boot selection change or restart.
            }
        }
        record(row);
        frame.reset();
    }
}
void hold(const char* reason) {
    std::printf("HCP_REFERENCE {\"event\":\"blocked\",\"reason\":\"%s\"}\n", reason);
    std::fflush(stdout);
    for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
}
void print(const Record& r) {
    std::printf("HCP_REFERENCE {\"event\":\"frame\",\"sequence\":%lu,\"observed_us\":%llu,"
                "\"response_us\":%llu,\"fault\":%lu,\"lost\":%s,\"buffered_after\":%lu,"
                "\"kind\":%u,\"rx_hex\":\"",
                static_cast<unsigned long>(r.sequence),
                static_cast<unsigned long long>(r.observed_us),
                static_cast<unsigned long long>(r.response_us), static_cast<unsigned long>(r.fault),
                r.lost ? "true" : "false", static_cast<unsigned long>(r.buffered_after),
                static_cast<unsigned>(r.reply.kind));
    for (unsigned i = 0; i < r.bytes; ++i) std::printf("%02x", r.rx[i]);
    std::printf("\",\"reply_hex\":\"");
    for (unsigned i = 0; i < r.reply.size; ++i) std::printf("%02x", r.reply.bytes[i]);
    std::printf("\",\"sent\":%s}\n", r.sent ? "true" : "false");
}
} // namespace

extern "C" void app_main() {
    uint8_t mac[6]{};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    const auto* app = esp_app_get_description();
    std::printf("HCP_REFERENCE {\"event\":\"boot\",\"project\":\"%s\",\"version\":\"%s\","
                "\"board\":\"atoms3_lite_a131\",\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
                "\"commands\":false,\"uart\":\"57600_8E1\",\"idle_symbols\":%u}\n",
                app->project_name, app->version, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                idle_symbols);
    if (std::memcmp(mac, expected_mac, sizeof(mac))) hold("physical_identity_mismatch");
    if (esp_reset_reason() != ESP_RST_POWERON) hold("requires_e4_off_usb_cold_cycle");
    traces = xQueueCreateStatic(trace_depth, sizeof(Record), trace_bytes, &trace_storage);
    if (!traces) hold("trace_queue_unavailable");
    uart_config_t config{};
    config.baud_rate  = 57600;
    config.data_bits  = UART_DATA_8_BITS;
    config.parity     = UART_PARITY_EVEN;
    config.stop_bits  = UART_STOP_BITS_1;
    config.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
    config.source_clk = UART_SCLK_DEFAULT;
    ESP_ERROR_CHECK(uart_param_config(port, &config));
    ESP_ERROR_CHECK(uart_set_pin(port, 6, 5, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_ERROR_CHECK(uart_driver_install(port, 4096, 0, 64, &events, 0));
    ESP_ERROR_CHECK(uart_set_rx_full_threshold(port, 64));
    ESP_ERROR_CHECK(uart_set_rx_timeout(port, idle_symbols));
    uart_set_always_rx_timeout(port, true);
    bus_handle =
        xTaskCreateStaticPinnedToCore(bus_task, "hcp_reference", bus_stack_bytes, nullptr,
                                      configMAX_PRIORITIES - 2, task_stack, &task_storage, 1);
    if (!bus_handle) hold("bus_task_unavailable");
    while (!armed.load(std::memory_order_acquire)) vTaskDelay(pdMS_TO_TICKS(1));
    std::printf("HCP_REFERENCE {\"event\":\"armed\",\"up_us\":%lld,\"commands\":false}\n",
                esp_timer_get_time());
    int64_t next_summary = 0;
    for (;;) {
        Record row;
        for (unsigned i = 0; i < 16 && xQueueReceive(traces, &row, 0) == pdTRUE; ++i) print(row);
        const auto now = esp_timer_get_time();
        if (now >= next_summary) {
            next_summary = now + 1000000;
            std::printf("HCP_REFERENCE {\"event\":\"summary\",\"up_us\":%lld,\"records\":%lu,"
                        "\"dropped\":%lu,\"rx_bytes\":%lu,\"uart_errors\":%lu,\"replies\":%lu,"
                        "\"tx_errors\":%lu,\"bus_stack_min\":%u}\n",
                        now, static_cast<unsigned long>(records.load()),
                        static_cast<unsigned long>(drops.load()),
                        static_cast<unsigned long>(received_bytes.load()),
                        static_cast<unsigned long>(faults.load()),
                        static_cast<unsigned long>(replies.load()),
                        static_cast<unsigned long>(tx_errors.load()),
                        static_cast<unsigned>(uxTaskGetStackHighWaterMark(bus_handle)));
        }
        std::fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
