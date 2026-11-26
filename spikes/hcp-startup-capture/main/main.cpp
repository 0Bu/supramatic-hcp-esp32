// SPDX-License-Identifier: AGPL-3.0-only
// Passive USB-only receiver: no ULP, NVS, network, HAP, bus reply or OTA receiver.
#include "../../../main/board_profile.hpp"
#include "driver/gpio.h"
#include "driver/rmt_rx.h"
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
constexpr unsigned    resolution = 2000000, symbols_per_record = 192, records = 64;
constexpr unsigned    idle_limit_ns = 5000000;
constexpr gpio_num_t  rx_pin = GPIO_NUM_5, tx_pin = GPIO_NUM_6;
constexpr uart_port_t uart_port       = UART_NUM_1;
constexpr uint8_t     expected_mac[6] = {SUPRAMATIC_CAPTURE_MAC};
static_assert(supramatic::board::rx_gpio == rx_pin && supramatic::board::tx_gpio == tx_pin);

struct Capture {
    rmt_symbol_word_t symbols[symbols_per_record];
    uint64_t          arm_us{}, done_us{};
    uint32_t          count{}, level_after{}, idle_before{}, low_before{};
};
Capture               captures[records];
std::atomic<uint32_t> published{}, idle_pages{}, low_pages{}, callback_errors{};
static_assert(std::atomic<uint32_t>::is_always_lock_free);
rmt_receive_config_t receive_config{};

bool received(rmt_channel_handle_t channel, const rmt_rx_done_event_data_t* event, void*) {
    const uint32_t index = published.load(std::memory_order_relaxed);
    if (index >= records) return false;
    const auto count = event->num_symbols;
    if (count > symbols_per_record) {
        ++callback_errors;
        return false;
    }
    bool any_low = false, any_high = false;
    for (size_t i = 0; i < count; ++i) {
        const auto s = event->received_symbols[i];
        if (s.duration0) (s.level0 ? any_high : any_low) = true;
        if (s.duration1) (s.level1 ? any_high : any_low) = true;
    }
    // RMT can time out on an unchanged line. Keep initial idle out of the fixed
    // record budget; coalesce repeated all-low pages rather than lose the later
    // boot message during a prolonged low interval. Counters are never hidden.
    const bool low_only = any_low && !any_high;
    const bool keep     = any_low && (!low_only || !low_pages.load(std::memory_order_relaxed));
    if (!any_low) ++idle_pages;
    if (low_only) ++low_pages;
    if (keep) {
        auto& c       = captures[index];
        c.count       = count;
        c.done_us     = esp_timer_get_time();
        c.level_after = gpio_get_level(rx_pin);
        c.idle_before = idle_pages;
        c.low_before  = low_pages;
        published.store(index + 1, std::memory_order_release);
    }
    const uint32_t next = published.load(std::memory_order_relaxed);
    if (next < records) {
        captures[next].arm_us = esp_timer_get_time();
        if (rmt_receive(channel, captures[next].symbols, sizeof(captures[next].symbols),
                        &receive_config) != ESP_OK)
            ++callback_errors; // No automatic retry or reconfiguration.
    }
    return false;
}

void hold(const char* reason) {
    std::printf("HCP_CAPTURE {\"event\":\"blocked\",\"reason\":\"%s\"}\n", reason);
    std::fflush(stdout);
    for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
}
void print_capture(unsigned index) {
    const auto& c = captures[index]; // Published records are immutable.
    std::printf("HCP_CAPTURE {\"event\":\"rmt\",\"index\":%u,\"arm_us\":%llu,"
                "\"done_us\":%llu,\"count\":%u,\"capacity_reached\":%s,"
                "\"level_after\":%u,\"idle_pages\":%u,\"low_pages\":%u,\"symbols\":[",
                index, static_cast<unsigned long long>(c.arm_us),
                static_cast<unsigned long long>(c.done_us), static_cast<unsigned>(c.count),
                c.count >= symbols_per_record ? "true" : "false",
                static_cast<unsigned>(c.level_after), static_cast<unsigned>(c.idle_before),
                static_cast<unsigned>(c.low_before));
    for (unsigned i = 0; i < c.count && i < symbols_per_record; ++i) {
        const auto s = c.symbols[i];
        std::printf("%s[%u,%u,%u,%u]", i ? "," : "", s.level0, s.duration0, s.level1, s.duration1);
    }
    std::printf("]}\n");
}
} // namespace

extern "C" void app_main() {
    uint8_t mac[6]{};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    const auto* app = esp_app_get_description();
    std::printf("HCP_CAPTURE {\"event\":\"boot\",\"project\":\"%s\",\"version\":\"%s\","
                "\"board\":\"atoms3_lite_a131\",\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
                "\"tx_mode\":\"idle_high_only\",\"resolution_hz\":%u,\"idle_limit_ns\":%u}\n",
                app->project_name, app->version, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                resolution, idle_limit_ns);
    if (std::memcmp(mac, expected_mac, sizeof(mac))) hold("physical_identity_mismatch");
    // Never steal GPIO/RTC ownership from a retained ULP after a warm USB reset.
    if (esp_reset_reason() != ESP_RST_POWERON) hold("requires_e4_off_usb_cold_cycle");
    ESP_ERROR_CHECK(gpio_set_level(tx_pin, 1));
    ESP_ERROR_CHECK(gpio_set_direction(tx_pin, GPIO_MODE_OUTPUT));
    uart_config_t uart_config{};
    uart_config.baud_rate  = 57600;
    uart_config.data_bits  = UART_DATA_8_BITS;
    uart_config.parity     = UART_PARITY_EVEN;
    uart_config.stop_bits  = UART_STOP_BITS_1;
    uart_config.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
    uart_config.source_clk = UART_SCLK_DEFAULT;
    ESP_ERROR_CHECK(uart_param_config(uart_port, &uart_config));
    // RX only. GPIO6 is never connected to a UART/RMT transmit signal.
    ESP_ERROR_CHECK(uart_set_pin(uart_port, UART_PIN_NO_CHANGE, rx_pin, UART_PIN_NO_CHANGE,
                                 UART_PIN_NO_CHANGE));
    QueueHandle_t uart_events{};
    ESP_ERROR_CHECK(uart_driver_install(uart_port, 4096, 0, 64, &uart_events, 0));
    ESP_ERROR_CHECK(uart_set_rx_timeout(uart_port, 3));
    rmt_rx_channel_config_t config{};
    config.gpio_num          = rx_pin;
    config.clk_src           = RMT_CLK_SRC_DEFAULT;
    config.resolution_hz     = resolution;
    config.mem_block_symbols = symbols_per_record;
    config.intr_priority     = 2;
    rmt_channel_handle_t channel{};
    ESP_ERROR_CHECK(rmt_new_rx_channel(&config, &channel));
    rmt_rx_event_callbacks_t callbacks{};
    callbacks.on_recv_done = received;
    ESP_ERROR_CHECK(rmt_rx_register_event_callbacks(channel, &callbacks, nullptr));
    ESP_ERROR_CHECK(rmt_enable(channel));
    receive_config.signal_range_min_ns = 0;
    receive_config.signal_range_max_ns = idle_limit_ns;
    captures[0].arm_us                 = esp_timer_get_time();
    ESP_ERROR_CHECK(
        rmt_receive(channel, captures[0].symbols, sizeof(captures[0].symbols), &receive_config));
    std::printf("HCP_CAPTURE {\"event\":\"armed\",\"up_us\":%lld,\"rx_level\":%d,"
                "\"uart\":\"57600_8E1\",\"commands\":false,\"rmt_records\":%u}\n",
                esp_timer_get_time(), gpio_get_level(rx_pin), records);
    unsigned printed = 0, uart_faults = 0;
    int64_t  next_summary = 0;
    for (;;) {
        uart_event_t event{};
        if (xQueueReceive(uart_events, &event, pdMS_TO_TICKS(10)) == pdTRUE) {
            const auto now = esp_timer_get_time();
            if (event.type == UART_DATA) {
                size_t remaining = event.size;
                while (remaining) {
                    uint8_t    bytes[256];
                    const auto wanted = remaining < sizeof(bytes) ? remaining : sizeof(bytes);
                    const int  count  = uart_read_bytes(uart_port, bytes, wanted, 0);
                    if (count <= 0) break;
                    std::printf("HCP_CAPTURE {\"event\":\"uart_data\",\"observed_us\":%lld,"
                                "\"bytes\":%d,\"hex\":\"",
                                now, count);
                    for (int i = 0; i < count; ++i) std::printf("%02x", bytes[i]);
                    std::printf("\"}\n");
                    remaining -= static_cast<size_t>(count);
                }
            } else {
                ++uart_faults;
                std::printf("HCP_CAPTURE {\"event\":\"uart_event\",\"observed_us\":%lld,"
                            "\"type\":%d,\"size\":%u}\n",
                            now, event.type, static_cast<unsigned>(event.size));
            }
        }
        const uint32_t available = published.load(std::memory_order_acquire);
        while (printed < available) print_capture(printed++);
        const auto now = esp_timer_get_time();
        if (now >= next_summary) {
            next_summary = now + 1000000;
            std::printf("HCP_CAPTURE {\"event\":\"summary\",\"up_us\":%lld,\"records\":%u,"
                        "\"capacity\":%u,\"idle_pages\":%u,\"low_pages\":%u,"
                        "\"rmt_errors\":%u,\"uart_events\":%u,\"rx_level\":%d}\n",
                        now, static_cast<unsigned>(available), records,
                        static_cast<unsigned>(idle_pages.load(std::memory_order_relaxed)),
                        static_cast<unsigned>(low_pages.load(std::memory_order_relaxed)),
                        static_cast<unsigned>(callback_errors.load(std::memory_order_relaxed)),
                        uart_faults, gpio_get_level(rx_pin));
        }
        std::fflush(stdout);
    }
}
