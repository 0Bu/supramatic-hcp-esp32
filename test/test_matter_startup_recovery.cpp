// SPDX-License-Identifier: MIT
// Exercise Matter startup failure boundaries (before vs after esp_matter::start() activates CHIP)
// and incomplete first-commissioning handoff recovery against bounded SDK and NVS fixtures.
#include "logic/matter_handoff.hpp"
#include "esp_err.h"
#include "nvs.h"
#include "freertos/semphr.h"
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

struct ChipError {
    uint32_t value{};
    uint32_t AsInteger() const { return value; }
    bool     operator==(const ChipError& other) const { return value == other.value; }
    bool     operator!=(const ChipError& other) const { return value != other.value; }
};
using CHIP_ERROR = ChipError;
constexpr ChipError CHIP_NO_ERROR{};

namespace {
std::map<std::string, uint8_t> nvs_u8;
unsigned                       partition_erases{};
unsigned                       node_destroys{};
unsigned                       aai_unregisters{};
bool                           sdk_started{};
esp_err_t                      sdk_start_result = ESP_OK;
bool                           sdk_mark_started_before_error{};
bool                           tag_fail{};
bool                           schedule_fail{};
bool                           nvs_reset_write_fail{};
uint32_t                       fake_rand = 1234567;
} // namespace

uint32_t    esp_random() { return fake_rand += 101; }
void        esp_fill_random(void* buf, size_t len) { std::memset(buf, 0x5A, len); }
inline void vTaskDelay(TickType_t) {}

esp_err_t nvs_flash_erase_partition(const char* name) {
    assert(std::strcmp(name, "matter_nvs") == 0);
    ++partition_erases;
    return ESP_OK;
}
esp_err_t nvs_open(const char* ns, int, nvs_handle_t* handle) {
    assert(std::strcmp(ns, "sm_matter") == 0);
    *handle = 1;
    return ESP_OK;
}
esp_err_t nvs_get_u8(nvs_handle_t, const char* key, uint8_t* value) {
    auto it = nvs_u8.find(key);
    if (it == nvs_u8.end()) return ESP_ERR_NVS_NOT_FOUND;
    *value = it->second;
    return ESP_OK;
}
esp_err_t nvs_set_u8(nvs_handle_t, const char* key, uint8_t value) {
    if (nvs_reset_write_fail) return ESP_FAIL;
    nvs_u8[key] = value;
    return ESP_OK;
}
esp_err_t nvs_erase_all(nvs_handle_t) {
    nvs_u8.clear();
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
void      nvs_close(nvs_handle_t) {}

namespace chip {
namespace System::Clock {
unsigned Seconds32(unsigned s) { return s; }
} // namespace System::Clock
struct FabricInfo {
    unsigned index{};
    unsigned GetFabricIndex() const { return index; }
};
struct FabricTable {
    std::vector<FabricInfo> entries;
    unsigned                deletes{};
    bool                    failing{};
    size_t                  FabricCount() const { return entries.size(); }
    const FabricInfo*       begin() const { return entries.data(); }
    ChipError               Delete(unsigned index) {
        ++deletes;
        if (failing) return {1};
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].GetFabricIndex() == index) {
                entries.erase(entries.begin() + static_cast<long>(i));
                return CHIP_NO_ERROR;
            }
        }
        return {1};
    }
};
struct CommissioningWindowManager {
    unsigned closed{};
    bool     open{};
    bool     fail_open{};
    void     CloseCommissioningWindow() {
        ++closed;
        open = false;
    }
    bool      IsCommissioningWindowOpen() const { return open; }
    ChipError OpenBasicCommissioningWindow(unsigned) {
        if (fail_open) return {1};
        open = true;
        return CHIP_NO_ERROR;
    }
};
struct Server {
    FabricTable                 table;
    CommissioningWindowManager  window;
    FabricTable&                GetFabricTable() { return table; }
    CommissioningWindowManager& GetCommissioningWindowManager() { return window; }
    static Server&              GetInstance() {
        static Server s;
        return s;
    }
};
namespace DeviceLayer {
struct ChipDeviceEvent {};
struct Platform {
    bool lock_busy{};
    void (*scheduled_fn)(intptr_t){};
    intptr_t  scheduled_ctx{};
    bool      TryLockChipStack() { return !lock_busy; }
    void      UnlockChipStack() {}
    ChipError ScheduleWork(void (*fn)(intptr_t), intptr_t ctx) {
        if (schedule_fail) return {7};
        scheduled_fn  = fn;
        scheduled_ctx = ctx;
        return CHIP_NO_ERROR;
    }
};
Platform& PlatformMgr() {
    static Platform p;
    return p;
}
} // namespace DeviceLayer
namespace app {
struct AttributeAccessInterface {};
struct AttributeAccessInterfaceRegistry {
    static AttributeAccessInterfaceRegistry& Instance() {
        static AttributeAccessInterfaceRegistry reg;
        return reg;
    }
    void Unregister(AttributeAccessInterface*) { ++aai_unregisters; }
};
namespace Clusters::BasicInformation {
constexpr uint32_t Id = 0x28;
}
namespace DataModel::Provider {
struct SemanticTag {
    uint8_t namespaceID{};
    uint8_t tag{};
};
} // namespace DataModel::Provider
} // namespace app
} // namespace chip

namespace esp_matter {
struct node_t {};
struct endpoint_t {};
struct cluster_t {};
node_t     fake_node;
endpoint_t fake_root;
cluster_t  fake_basic;
namespace node {
struct config_t {
    struct {
        struct {
            char node_label[32]{};
        } basic_information;
    } root_node;
};
node_t*   create(config_t*, void (*)(int), void (*)(int)) { return &fake_node; }
esp_err_t destroy() {
    ++node_destroys;
    return ESP_OK;
}
} // namespace node
namespace endpoint {
endpoint_t* get(node_t*, uint16_t) { return &fake_root; }
esp_err_t   set_semantic_tags(endpoint_t*, void*, size_t) { return tag_fail ? ESP_FAIL : ESP_OK; }
} // namespace endpoint
namespace cluster {
cluster_t* get(endpoint_t*, uint32_t) { return &fake_basic; }
namespace basic_information::event {
bool create_leave(cluster_t*) { return true; }
} // namespace basic_information::event
} // namespace cluster
void      set_custom_commissionable_data_provider(void*) {}
void      set_custom_device_instance_info_provider(void*) {}
bool      is_started() { return sdk_started; }
esp_err_t start(void (*)(const chip::DeviceLayer::ChipDeviceEvent*, intptr_t)) {
    if (sdk_start_result == ESP_OK) {
        sdk_started = true;
        return ESP_OK;
    }
    if (sdk_mark_started_before_error) sdk_started = true;
    return sdk_start_result;
}
} // namespace esp_matter

namespace supramatic::diagnostics {
void print(const char*, ...) {}
} // namespace supramatic::diagnostics
#define ESP_LOGE(...) ((void)0)

namespace supramatic::matter_setup {
Config                   config{}, stored{};
std::atomic<bool>        running{};
std::atomic<bool>        monitor_running{}, wifi_provisioned{}, fault{};
std::atomic<const char*> fault_reason{"none"};
std::atomic<uint32_t>    fault_code{};
std::atomic<bool>        commissioned{}, credentials_dirty{}, initial_fabric_state_known{};
std::atomic<unsigned>    fabrics{};
std::atomic<bool>        ble_memory_released{}, last_fabric_removed{};
std::atomic<bool>        handoff_recovery_reboot{};
std::atomic<bool>        commissioning_window_open{};
StaticSemaphore_t        pairing_mutex_storage{};
SemaphoreHandle_t        pairing_mutex{};
uint16_t light_endpoint_id = 1, closure_endpoint_id = 2, closure_panel_endpoint_id = 3;
esp_matter::endpoint_t *light_endpoint{}, *closure_endpoint{}, *closure_panel_endpoint{};
constexpr uint8_t       kNamespaceClosure = 0x44;
constexpr uint8_t       kTagGarageDoor    = 0x05;
chip::app::AttributeAccessInterface light_read_access{};
struct ProviderStub {
} provider;
struct ProductInfo {};
bool     update_codes_ok = true;
unsigned code_prints{};

esp_err_t load_config(Config& out, bool& missing) {
    if (valid(stored)) {
        out     = stored;
        missing = false;
    } else {
        missing = true;
    }
    return ESP_OK;
}
esp_err_t save_config(const Config& value) {
    stored = value;
    return ESP_OK;
}
void attribute_cb(int) {}
void identify_cb(int) {}
void event_cb(const chip::DeviceLayer::ChipDeviceEvent*, intptr_t) {}
bool create_light(esp_matter::node_t*) {
    static esp_matter::endpoint_t ep;
    light_endpoint    = &ep;
    light_endpoint_id = 1;
    return true;
}
bool create_closure(esp_matter::node_t*) {
    static esp_matter::endpoint_t ep1, ep2;
    closure_endpoint          = &ep1;
    closure_endpoint_id       = 2;
    closure_panel_endpoint    = &ep2;
    closure_panel_endpoint_id = 3;
    return true;
}
void report_light(intptr_t) {}
void report_closure(intptr_t) {}
void update_pairing_codes() {
    if (update_codes_ok && chip::Server::GetInstance().GetCommissioningWindowManager().open)
        commissioning_window_open.store(true);
}
void print_codes(intptr_t) {
    ++code_prints;
    update_pairing_codes();
}
const char* state() {
    return fault.load() ? "error" : commissioned.load() ? "active" : "commissioning";
}
bool erase();

#include "startup_recovery.inc"

void reset_all() {
    nvs_u8.clear();
    partition_erases = node_destroys = aai_unregisters = code_prints = 0;
    sdk_started = sdk_mark_started_before_error = tag_fail = schedule_fail = nvs_reset_write_fail =
        false;
    sdk_start_result = ESP_OK;
    config = stored = {};
    running.store(false);
    monitor_running.store(false);
    wifi_provisioned.store(false);
    fault.store(false);
    fault_reason.store("none");
    fault_code.store(0);
    commissioned.store(false);
    credentials_dirty.store(false);
    initial_fabric_state_known.store(false);
    fabrics.store(0);
    ble_memory_released.store(false);
    last_fabric_removed.store(false);
    handoff_recovery_reboot.store(false);
    commissioning_window_open.store(false);
    pairing_mutex          = nullptr;
    light_endpoint         = nullptr;
    closure_endpoint       = nullptr;
    closure_panel_endpoint = nullptr;
    update_codes_ok        = true;
    auto& server           = chip::Server::GetInstance();
    server.table           = {};
    server.window          = {};
    auto& platform         = chip::DeviceLayer::PlatformMgr();
    platform               = {};
}
} // namespace supramatic::matter_setup

int main() {
    using namespace supramatic::matter_setup;
    auto& server   = chip::Server::GetInstance();
    auto& platform = chip::DeviceLayer::PlatformMgr();

    // --- Finding #6: Pre-start vs Post-start esp_matter::start() failures ---
    // 1. Pre-start failure (is_started() == false): cleanup_prestart runs, running stays false,
    // and factory reset may safely erase matter_nvs directly.
    reset_all();
    sdk_start_result              = ESP_FAIL;
    sdk_mark_started_before_error = false;
    assert(!start(false));
    assert(!running && fault.load() && std::strcmp(fault_reason.load(), "stack_start") == 0);
    assert(node_destroys == 1 && aai_unregisters == 1);
    assert(erase());
    assert(partition_erases == 1 && nvs_u8.find("reset") == nvs_u8.end());

    // 2. Late post-start failure (CHIP started & is_started() == true before trailing NVS error):
    // must NOT run cleanup_prestart, must mark running = true, and erase() must NOT erase live
    // matter_nvs; instead it defers erasure via sm_matter/reset = 1 to next safe pre-start boot.
    reset_all();
    server.table.entries.push_back(chip::FabricInfo{1});
    sdk_start_result              = ESP_ERR_INVALID_STATE;
    sdk_mark_started_before_error = true;
    assert(!start(true));
    assert(running && fault.load() && std::strcmp(fault_reason.load(), "stack_start") == 0);
    assert(fault_code.load() == static_cast<uint32_t>(ESP_ERR_INVALID_STATE));
    assert(node_destroys == 0 && aai_unregisters == 0);
    assert(erase());
    assert(partition_erases == 0);
    assert(server.table.FabricCount() == 0);
    assert(nvs_u8["reset"] == 1);

    // 2b. Even if remove_fabrics() fails during a faulted late-start reset, erase() still
    // refuses live partition erasure and persists the deferred reset marker.
    reset_all();
    server.table.entries.push_back(chip::FabricInfo{1});
    server.table.failing          = true;
    sdk_start_result              = ESP_FAIL;
    sdk_mark_started_before_error = true;
    assert(!start(true));
    assert(running && fault.load());
    assert(erase());
    assert(partition_erases == 0 && nvs_u8["reset"] == 1);

    // 2c. On the next boot (pre-start), start() sees sm_matter/reset == 1, erases matter_nvs
    // safely before esp_matter::start(), and boots cleanly.
    running          = false;
    sdk_started      = false;
    sdk_start_result = ESP_OK;
    fault.store(false);
    fault_reason.store("none");
    fault_code.store(0);
    server.table.entries.clear();
    server.table.failing = false;
    assert(start(false));
    assert(partition_erases == 1 && nvs_u8.find("reset") == nvs_u8.end() && running && !fault);

    // --- Finding #5: Interrupted first Matter commissioning recovery ---
    // 3. Restart between fabric commit and durable Wi-Fi save (wifi_configured == false,
    // FabricCount == 1) even before kBLEDeinitialized fires: with
    // CONFIG_USE_BLE_ONLY_FOR_COMMISSIONING=y, esp_matter already scheduled BLE shutdown ahead of
    // complete_initial_fabric_sync (and OpenBasicCommissioningWindow would still return OK with
    // BleLayer shut down). Recovery must delete the orphaned fabric without touching Wi-Fi/HomeKit
    // NVS and deterministically request a clean reboot into FabricCount == 0.
    reset_all();
    server.table.entries.push_back(chip::FabricInfo{1});
    assert(start(false));
    assert(platform.scheduled_fn != nullptr);
    platform.scheduled_fn(platform.scheduled_ctx);
    assert(initial_fabric_state_known.load());
    assert(server.table.FabricCount() == 0 && server.table.deletes == 1);
    assert(!commissioned.load() && !credentials_dirty.load() && !commissioning_window_open.load());
    assert(recovery_restart_required());
    assert(partition_erases == 0);

    // 3b. Following that clean recovery reboot, FabricCount is 0 so CHIP boots cleanly into BLE
    // commissioning and emits pairing codes without requesting another restart.
    running.store(false);
    sdk_started = false;
    initial_fabric_state_known.store(false);
    handoff_recovery_reboot.store(false);
    ble_memory_released.store(false);
    commissioning_window_open.store(false);
    server.window.open = true; // CHIP Server::Init opens BLE window when FabricCount == 0.
    code_prints        = 0;
    assert(start(false));
    assert(platform.scheduled_fn != nullptr);
    platform.scheduled_fn(platform.scheduled_ctx);
    assert(initial_fabric_state_known.load() && server.table.FabricCount() == 0);
    assert(code_prints == 1 && commissioning_window_open.load() && !recovery_restart_required());

    // 4. Same interrupted first commissioning when BLE was already reclaimed on startup:
    // removes orphaned fabric and requests a single clean restart to restore BLE commissioning.
    reset_all();
    server.table.entries.push_back(chip::FabricInfo{1});
    ble_memory_released.store(true);
    assert(start(false));
    platform.scheduled_fn(platform.scheduled_ctx);
    assert(initial_fabric_state_known.load());
    assert(server.table.FabricCount() == 0 && server.table.deletes == 1);
    assert(!commissioned.load() && !commissioning_window_open.load());
    assert(recovery_restart_required());

    // 5. Storage failure removing the orphaned fabric latches a fault instead of looping.
    reset_all();
    server.table.entries.push_back(chip::FabricInfo{1});
    server.table.failing = true;
    assert(start(false));
    platform.scheduled_fn(platform.scheduled_ctx);
    assert(fault.load() && std::strcmp(fault_reason.load(), "handoff_recovery") == 0);
    assert(!commissioned.load() && !recovery_restart_required());

    // 6. Normal boot with saved Wi-Fi and retained fabric preserves the fabric untouched.
    reset_all();
    server.table.entries.push_back(chip::FabricInfo{1});
    assert(start(true));
    platform.scheduled_fn(platform.scheduled_ctx);
    assert(server.table.FabricCount() == 1 && server.table.deletes == 0);
    assert(commissioned.load() && !recovery_restart_required());

    std::puts("Matter startup & handoff recovery: late SDK start failure, deferred erase and "
              "incomplete first-commissioning recovery passed");
    return 0;
}
