// SPDX-License-Identifier: MIT
// Exercise the delivered callbacks, including completion before BLE memory reclamation.
#define CONFIG_LWIP_IPV6 1
#include "logic/setup_config.hpp"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <cstring>
using esp_err_t        = int;
constexpr int ESP_OK   = 0;
constexpr int ESP_FAIL = -1;
struct esp_netif_t {};
struct esp_ip4_addr_t {
    uint32_t addr{};
};
struct esp_netif_ip_info_t {
    esp_ip4_addr_t ip{};
};
struct esp_ip6_addr_t {
    uint32_t addr[4]{};
};
struct wifi_ap_record_t {
    uint8_t ssid[33]{};
};
struct wifi_sta_config_t {
    uint8_t ssid[32]{};
    uint8_t password[64]{};
};
struct wifi_config_t {
    wifi_sta_config_t sta{};
};
enum wifi_interface_t { WIFI_IF_STA = 0 };
namespace {
esp_netif_t    fake_netif{};
bool           netif_present = true, netif_up = true;
uint32_t       fake_ipv4{};
bool           fake_ip6_global_ok{}, fake_ip6_linklocal_ok{};
esp_ip6_addr_t fake_ip6_global{}, fake_ip6_linklocal{};
bool           fake_ap_ok = true, fake_cfg_ok = true;
char           fake_ap_ssid[33]{"ExampleLab"};
char           fake_cfg_ssid[32]{"ExampleLab"};
char           fake_cfg_pass[64]{"test-wifi-pass"};
} // namespace
esp_netif_t* esp_netif_get_handle_from_ifkey(const char* key) {
    assert(std::strcmp(key, "WIFI_STA_DEF") == 0);
    return netif_present ? &fake_netif : nullptr;
}
bool      esp_netif_is_netif_up(esp_netif_t* n) { return n == &fake_netif && netif_up; }
esp_err_t esp_netif_get_ip_info(esp_netif_t* n, esp_netif_ip_info_t* out) {
    if (n != &fake_netif) return ESP_FAIL;
    out->ip.addr = fake_ipv4;
    return ESP_OK;
}
esp_err_t esp_netif_get_ip6_global(esp_netif_t* n, esp_ip6_addr_t* out) {
    if (n != &fake_netif || !fake_ip6_global_ok) return ESP_FAIL;
    *out = fake_ip6_global;
    return ESP_OK;
}
esp_err_t esp_netif_get_ip6_linklocal(esp_netif_t* n, esp_ip6_addr_t* out) {
    if (n != &fake_netif || !fake_ip6_linklocal_ok) return ESP_FAIL;
    *out = fake_ip6_linklocal;
    return ESP_OK;
}
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t* ap) {
    if (!fake_ap_ok) return ESP_FAIL;
    *ap = {};
    std::memcpy(ap->ssid, fake_ap_ssid, sizeof(ap->ssid));
    return ESP_OK;
}
esp_err_t esp_wifi_get_config(wifi_interface_t iface, wifi_config_t* cfg) {
    assert(iface == WIFI_IF_STA);
    if (!fake_cfg_ok) return ESP_FAIL;
    *cfg = {};
    std::memcpy(cfg->sta.ssid, fake_cfg_ssid, sizeof(cfg->sta.ssid));
    std::memcpy(cfg->sta.password, fake_cfg_pass, sizeof(cfg->sta.password));
    return ESP_OK;
}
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
std::atomic<bool> running{true}, fault{};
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

    // take_credentials() must persist Wi-Fi credentials on IPv6-only networks (global or
    // link-local) as well as IPv4 so Matter commissioning survives reboot without DHCPv4.
    running           = true;
    fault             = false;
    wifi_provisioned  = false;
    credentials_dirty = true;
    setup::Credentials creds{};
    // Neither IPv4 nor IPv6 -> refused.
    assert(!take_credentials(creds));
    // All-zero IPv6 -> refused.
    fake_ip6_global_ok = true;
    fake_ip6_global    = {};
    assert(!take_credentials(creds));
    // Global IPv6 without IPv4 -> accepted.
    fake_ip6_global.addr[0] = 0x20010db8U;
    assert(take_credentials(creds));
    assert(std::strcmp(creds.ssid, "ExampleLab") == 0 &&
           std::strcmp(creds.password, "test-wifi-pass") == 0);
    // Link-local IPv6 without IPv4 or global IPv6 -> accepted.
    fake_ip6_global_ok         = false;
    fake_ip6_linklocal_ok      = true;
    fake_ip6_linklocal.addr[0] = 0xfe800000U;
    creds                      = {};
    assert(take_credentials(creds));
    assert(std::strcmp(creds.ssid, "ExampleLab") == 0);
    // Netif down -> refused even with IPv6 present.
    netif_up = false;
    assert(!take_credentials(creds));
    netif_up = true;
    // IPv4-only (RFC 5737 TEST-NET-1 192.0.2.7) -> accepted.
    fake_ip6_linklocal_ok = false;
    fake_ipv4             = 0x070200c0U;
    assert(take_credentials(creds));
    // Mismatched AP SSID -> refused.
    std::strcpy(fake_ap_ssid, "OtherAP");
    assert(!take_credentials(creds));
    std::strcpy(fake_ap_ssid, "ExampleLab");
    // credentials_saved() clears credentials_dirty and marks wifi_provisioned.
    credentials_saved();
    assert(!credentials_dirty.load() && wifi_provisioned.load() && !take_credentials(creds));

    std::puts("Matter callbacks: BLE reclamation gate, IPv4/IPv6 Wi-Fi credential handoff and "
              "physical Identify dispatch passed");
}
