// SPDX-License-Identifier: AGPL-3.0-only
// The status LED: the AtomS3 Lite's RMT-driven SK6812 pixel.
// Inputs arrive as atomics from the setup owner, the button handler and HomeKit's identify; only
// this task touches the hardware. It recomputes the phase every slice, so a change shows within
// one slice, and writes the pixel only when it changes.
#include "status_led.hpp"
#include "board_profile.hpp"
#include "diagnostics.hpp"
#include "monitoring.hpp"
#include "driver/rmt_tx.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <atomic>
#include <cstdio>

namespace supramatic::status_led {
namespace {
constexpr uint32_t    SLICE_MS         = 20;
constexpr uint32_t    task_stack_bytes = 3072;
std::atomic<uint16_t> input_bits{};
std::atomic<uint32_t> published_ms{};
std::atomic<uint8_t>  button_state{};
std::atomic<uint64_t> identify_until{};
std::atomic<bool>     matter_identifying{};
std::atomic<bool>     started{};
rmt_channel_handle_t  channel{};
rmt_encoder_handle_t  encoder{};
StaticTask_t          task_storage;
StackType_t           task_stack[task_stack_bytes / sizeof(StackType_t)];

enum : uint16_t {
    Started        = 1U << 0,
    Fault          = 1U << 1,
    SetupOpen      = 1U << 2,
    WifiConfigured = 1U << 3,
    WifiTesting    = 1U << 4,
    WifiConnected  = 1U << 5,
    HapReady       = 1U << 6,
    Paired         = 1U << 7,
    BusSeen        = 1U << 8,
};

uint64_t now_ms() { return static_cast<uint64_t>(esp_timer_get_time()) / 1000; }

led::Inputs current() {
    const uint16_t bits = input_bits.load(std::memory_order_acquire);
    led::Inputs    in;
    in.started         = bits & Started;
    in.fault           = (bits & Fault) || monitoring::inhibited();
    in.setup_open      = bits & SetupOpen;
    in.wifi_configured = bits & WifiConfigured;
    in.wifi_testing    = bits & WifiTesting;
    in.wifi_connected  = bits & WifiConnected;
    in.hap_ready       = bits & HapReady;
    in.paired          = bits & Paired;
    in.bus_seen        = bits & BusSeen;
    in.owner_age_ms =
        static_cast<uint32_t>(now_ms()) - published_ms.load(std::memory_order_relaxed);
    in.button        = static_cast<led::Override>(button_state.load(std::memory_order_relaxed));
    const auto until = identify_until.load(std::memory_order_relaxed);
    in.identify =
        matter_identifying.load(std::memory_order_relaxed) || (until != 0 && now_ms() < until);
    return in;
}

bool init_hardware() {
    rmt_tx_channel_config_t config{};
    config.gpio_num          = static_cast<gpio_num_t>(board::led_gpio);
    config.clk_src           = RMT_CLK_SRC_DEFAULT;
    config.resolution_hz     = 10'000'000; // 0.1-us ticks
    config.mem_block_symbols = 48;
    config.trans_queue_depth = 1;
    // SK6812 bits: 0 = 0.3 us high, 0.9 us low; 1 = 0.9 us high, 0.3 us low.
    rmt_bytes_encoder_config_t bits{};
    bits.bit0.level0     = 1;
    bits.bit0.duration0  = 3;
    bits.bit0.level1     = 0;
    bits.bit0.duration1  = 9;
    bits.bit1.level0     = 1;
    bits.bit1.duration0  = 9;
    bits.bit1.level1     = 0;
    bits.bit1.duration1  = 3;
    bits.flags.msb_first = 1;
    return rmt_new_tx_channel(&config, &channel) == ESP_OK &&
           rmt_new_bytes_encoder(&bits, &encoder) == ESP_OK && rmt_enable(channel) == ESP_OK;
}

bool show(bool on, const led::Pattern& pattern) {
    // RMT retains the payload pointer. A timeout cannot release or overwrite that storage.
    static uint8_t grb[3];
    static bool    in_flight{};
    if (in_flight) {
        if (rmt_tx_wait_all_done(channel, 0) != ESP_OK) return false;
        in_flight = false;
    }
    // The pixel expects green, red, blue; the line idles low between frames, which latches.
    grb[0] = on ? pattern.g : 0;
    grb[1] = on ? pattern.r : 0;
    grb[2] = on ? pattern.b : 0;
    rmt_transmit_config_t once{};
    if (rmt_transmit(channel, encoder, grb, sizeof(grb), &once) != ESP_OK) return false;
    in_flight = true;
    if (rmt_tx_wait_all_done(channel, 10) != ESP_OK) return false;
    in_flight = false;
    return true;
}

void run(void*) {
    auto     shown = led::Phase::Off;
    uint64_t since = now_ms();
    int      state = -1; // -1: unknown, then 0/1
    for (;;) {
        const auto phase = led::phase(current());
        const auto now   = now_ms();
        if (phase != shown) {
            shown = phase;
            since = now;
            state = -1;
        }
        const auto pattern = led::pattern(phase);
        const bool on =
            led::lit(pattern, static_cast<int>((now - since) % led::period_ms(pattern)));
        if (static_cast<int>(on) != state) {
            if (show(on, pattern)) state = on;
        }
        vTaskDelay(pdMS_TO_TICKS(SLICE_MS));
    }
}
} // namespace

void start() {
    if (started.exchange(true)) return;
    if (!init_hardware()) {
        diagnostics::print("SETUP_LED gpio=%d error=init\n", board::led_gpio);
        return;
    }
    show(false, led::Pattern{});
    if (xTaskCreateStatic(run, "status_led", task_stack_bytes, nullptr, 1, task_stack,
                          &task_storage) == nullptr) {
        diagnostics::print("SETUP_LED gpio=%d error=task\n", board::led_gpio);
        return;
    }
    diagnostics::print("SETUP_LED gpio=%d rgb\n", board::led_gpio);
}

void publish(const led::Inputs& in) {
    const uint16_t bits =
        (in.started ? Started : 0) | (in.fault ? Fault : 0) | (in.setup_open ? SetupOpen : 0) |
        (in.wifi_configured ? WifiConfigured : 0) | (in.wifi_testing ? WifiTesting : 0) |
        (in.wifi_connected ? WifiConnected : 0) | (in.hap_ready ? HapReady : 0) |
        (in.paired ? Paired : 0) | (in.bus_seen ? BusSeen : 0);
    // Publish the monotonic stamp before the flags. Unsigned subtraction in the
    // independent renderer preserves the age across the 32-bit millisecond wrap.
    published_ms.store(static_cast<uint32_t>(now_ms()), std::memory_order_relaxed);
    input_bits.store(bits, std::memory_order_release);
}

void set_button(led::Override state) {
    button_state.store(static_cast<uint8_t>(state), std::memory_order_relaxed);
}

void identify() { identify_until.store(now_ms() + led::IDENTIFY_MS, std::memory_order_relaxed); }
void set_matter_identify(bool active) {
    matter_identifying.store(active, std::memory_order_relaxed);
}

} // namespace supramatic::status_led
