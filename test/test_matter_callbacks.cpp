// SPDX-License-Identifier: MIT
// Exercise the delivered callbacks, including completion before BLE memory reclamation.
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <cstring>
using esp_err_t      = int;
constexpr int ESP_OK = 0;
namespace chip::DeviceLayer {
enum class DeviceEventType {
    kCommissioningComplete,
    kBLEDeinitialized,
    kSecureSessionEstablished,
    kFabricRemoved,
    kFailSafeTimerExpired
};
struct ChipDeviceEvent {
    DeviceEventType Type;
};
} // namespace chip::DeviceLayer
namespace chip {
struct FabricTable {
    unsigned remaining = 1;
    unsigned FabricCount() const { return remaining; }
};
struct Server {
    FabricTable    table;
    static Server& GetInstance() {
        static Server server;
        return server;
    }
    FabricTable& GetFabricTable() { return table; }
};
} // namespace chip
namespace esp_matter::identification {
enum callback_type_t { START, STOP, EFFECT };
}
namespace supramatic::diagnostics {
const char* last_memory_stage{};
void        trace_memory(const char* stage) { last_memory_stage = stage; }
} // namespace supramatic::diagnostics
namespace supramatic::status_led {
bool     active{};
unsigned effects{};
void     set_matter_identify(bool value) { active = value; }
void     identify() { ++effects; }
} // namespace supramatic::status_led
namespace supramatic::matter_setup {
std::atomic<bool> running{true};
std::atomic<bool> wifi_provisioned{false}, initial_fabric_state_known{true}, commissioned{},
    credentials_dirty{}, ble_memory_released{}, last_fabric_removed{}, handoff_recovery_reboot{},
    commissioning_window_open{};
std::atomic<unsigned> fabrics{};
#include "matter_callbacks.inc"
} // namespace supramatic::matter_setup
int main() {
    using namespace supramatic;
    using namespace matter_setup;
    using chip::DeviceLayer::DeviceEventType;
    chip::DeviceLayer::ChipDeviceEvent event{DeviceEventType::kCommissioningComplete};
    assert(!http_start_ready());
    event_cb(&event, 0);
    assert(commissioned && credentials_dirty && fabrics.load() == 1 && !http_start_ready());
    event.Type = DeviceEventType::kBLEDeinitialized;
    event_cb(&event, 0);
    assert(http_start_ready());
    assert(!handoff_recovery_reboot.load());
    assert(std::strcmp(diagnostics::last_memory_stage, "matter_ble_released") == 0);
    chip::Server::GetInstance().table.remaining = 2;
    event.Type                                  = DeviceEventType::kSecureSessionEstablished;
    event_cb(&event, 0);
    assert(std::strcmp(diagnostics::last_memory_stage, "matter_session_open") == 0);
    assert(commissioned && fabrics.load() == 2 && http_start_ready());
    chip::Server::GetInstance().table.remaining = 1;
    event.Type                                  = DeviceEventType::kFabricRemoved;
    event_cb(&event, 0);
    assert(commissioned && fabrics.load() == 1 &&
           !last_fabric_removed); // Another fabric still owns the accessory.
    chip::Server::GetInstance().table.remaining = 0;
    event_cb(&event, 0);
    assert(!commissioned && fabrics.load() == 0 && last_fabric_removed && !credentials_dirty);
    assert(!http_start_ready());
    wifi_provisioned.store(true);
    initial_fabric_state_known = false;
    ble_memory_released        = false;
    assert(!http_start_ready()); // Initial fabric query is still in flight.
    initial_fabric_state_known = true;
    assert(http_start_ready()); // Saved Wi-Fi, zero fabrics after reboot.
    commissioned = true;
    assert(!http_start_ready()); // Retained fabric still awaits BLE reclamation.
    // Successful commissioning clears any prior recovery reboot request.
    handoff_recovery_reboot.store(true);
    event.Type = DeviceEventType::kCommissioningComplete;
    event_cb(&event, 0);
    assert(!handoff_recovery_reboot.load());
    running = false;
    assert(http_start_ready());
    using namespace esp_matter::identification;
    assert(identify_cb(START, 1, 0, 0, nullptr) == ESP_OK);
    assert(status_led::active);
    assert(identify_cb(STOP, 1, 0, 0, nullptr) == ESP_OK);
    assert(!status_led::active && status_led::effects == 0);
    identify_cb(EFFECT, 1, 0, 0, nullptr);
    assert(status_led::effects == 1);
    identify_cb(EFFECT, 1, 0xFF, 0, nullptr);
    identify_cb(EFFECT, 1, 0xFE, 0, nullptr);
    assert(!status_led::active && status_led::effects == 1);
    std::puts("Matter callbacks: BLE reclamation gate and physical Identify dispatch passed");
}
