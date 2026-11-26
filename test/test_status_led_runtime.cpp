// SPDX-License-Identifier: AGPL-3.0-only
// Execute the real RMT adapter with asynchronous pointer retention and injected failures.
#include "../main/status_led.cpp"
#include <cassert>
#include <cstring>
using namespace supramatic;
namespace {
uint64_t       clock_us{};
const uint8_t* payload{};
bool           blocked{}, transmit_fail{};
unsigned       transmissions{};
} // namespace
int64_t   esp_timer_get_time() { return clock_us; }
esp_err_t rmt_new_tx_channel(const rmt_tx_channel_config_t*, rmt_channel_handle_t*) {
    return ESP_OK;
}
esp_err_t rmt_new_bytes_encoder(const rmt_bytes_encoder_config_t*, rmt_encoder_handle_t*) {
    return ESP_OK;
}
esp_err_t rmt_enable(rmt_channel_handle_t) { return ESP_OK; }
esp_err_t rmt_transmit(rmt_channel_handle_t, rmt_encoder_handle_t, const void* data, size_t bytes,
                       const rmt_transmit_config_t*) {
    assert(bytes == 3);
    if (transmit_fail) return ESP_FAIL;
    payload = static_cast<const uint8_t*>(data);
    ++transmissions;
    return ESP_OK;
}
esp_err_t    rmt_tx_wait_all_done(rmt_channel_handle_t, int) { return blocked ? ESP_FAIL : ESP_OK; }
void         vTaskDelay(TickType_t) {}
TaskHandle_t xTaskCreateStatic(TaskFunction_t, const char*, uint32_t, void*, UBaseType_t,
                               StackType_t*, StaticTask_t*) {
    return nullptr;
}
int main() {
    using namespace status_led;
    blocked = true;
    assert(!show(true, led::Pattern{1, 2, 3}));
    assert(transmissions == 1 && payload[0] == 2 && payload[1] == 1 && payload[2] == 3);
    uint8_t saved[3];
    std::memcpy(saved, payload, 3);
    // A timed-out transaction retains the original storage through later show calls.
    assert(!show(false, led::Pattern{}));
    assert(transmissions == 1 && std::memcmp(saved, payload, 3) == 0);
    blocked = false;
    assert(show(false, led::Pattern{}) && transmissions == 2);
    transmit_fail = true;
    assert(!show(true, led::Pattern{1, 2, 3}));
    // An unused identify deadline must remain inactive after the old signed half-wrap.
    for (const auto ms :
         {uint64_t{0}, uint64_t{2147483649}, uint64_t{4294967297}, uint64_t{10000000000}}) {
        clock_us = ms * 1000;
        assert(!current().identify);
    }
    identify();
    assert(current().identify);
    clock_us += static_cast<uint64_t>(led::IDENTIFY_MS) * 1000;
    assert(!current().identify);
    identify_until.store(0);
    led::Inputs healthy;
    healthy.started = healthy.wifi_configured = healthy.wifi_connected = true;
    healthy.hap_ready = healthy.paired = healthy.bus_seen = true;
    // A blocked owner cannot leave its last green indication valid forever.
    // Run through both an ordinary timestamp and the 32-bit millisecond wrap.
    for (const auto ms : {uint64_t{1000}, uint64_t{0xffffffffU - 500U}}) {
        clock_us = ms * 1000;
        publish(healthy);
        assert(led::phase(current()) == led::Phase::Healthy);
        clock_us += static_cast<uint64_t>(led::OWNER_MAX_AGE_MS - 1) * 1000;
        assert(led::phase(current()) == led::Phase::Healthy);
        clock_us += 1000;
        assert(led::phase(current()) == led::Phase::Fault);
        publish(healthy);
        assert(led::phase(current()) == led::Phase::Healthy);
    }
    std::puts("LED runtime: asynchronous lifetime, timeout/retry, transmit failure and long uptime "
              "with stalled-owner expiry passed");
}
