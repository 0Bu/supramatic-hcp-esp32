// SPDX-License-Identifier: MIT
// The project owns Wi-Fi configuration; the HAP SDK never provisions or persists it.
#include "native_wifi.hpp"
#include "matter_setup.hpp"
#include "logic/wifi_credentials.hpp"
#include "esp_event.h"
#include "mdns.h"
#include "lwip/inet.h"
#include <cstring>
namespace supramatic::wifi {
namespace {
esp_netif_t* station{};
bool         started{};
bool         initialize_mdns() {
    const char* hostname = "supramatic-hcp-esp32";
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    char shared_hostname[17]{};
    // Agree on CHIP's primary name before HAP publishes; the UI keeps its fixed alias.
    if (!matter_setup::shared_mdns_hostname(shared_hostname, sizeof(shared_hostname))) return false;
    hostname = shared_hostname;
#endif
    if (mdns_init() != ESP_OK || mdns_hostname_set(hostname) != ESP_OK) return false;
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    // Pre-register the fixed UI delegate before CHIP starts. espressif/mdns 1.12.0 shares a single
    // binary semaphore (action_sema) across mdns_hostname_set() and mdns_delegate_hostname_add();
    // concurrent calls from CHIP and owner on IP_EVENT drop a wakeup and deadlock permanently.
    if (std::strcmp(hostname, "supramatic-hcp-esp32") != 0 &&
        mdns_delegate_hostname_add("supramatic-hcp-esp32", nullptr) != ESP_OK)
        return false;
#endif
    return true;
}
bool set_mode(wifi_mode_t requested) {
    if (requested == WIFI_MODE_NULL) {
        if (started && esp_wifi_stop() != ESP_OK) return false;
        started = false;
        return esp_wifi_set_mode(requested) == ESP_OK;
    }
    if (esp_wifi_set_mode(requested) != ESP_OK) return false;
    if (!started) {
        if (esp_wifi_start() != ESP_OK) return false;
        started = true;
    }
    return true;
}
} // namespace
bool initialize() {
    if (esp_netif_init() != ESP_OK) return false;
    const auto loop = esp_event_loop_create_default();
    if (loop != ESP_OK && loop != ESP_ERR_INVALID_STATE) return false;
    station = esp_netif_create_default_wifi_sta();
    if (!station || esp_netif_set_hostname(station, "supramatic-hcp-esp32") != ESP_OK) return false;
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable         = 0; // Must precede initialization, not only set_storage().
    return esp_wifi_init(&init) == ESP_OK && esp_wifi_set_storage(WIFI_STORAGE_RAM) == ESP_OK &&
           esp_wifi_set_mode(WIFI_MODE_NULL) == ESP_OK && initialize_mdns();
}
wifi_mode_t mode() {
    wifi_mode_t value = WIFI_MODE_NULL;
    (void)esp_wifi_get_mode(&value);
    return value;
}
bool enable_station(bool enabled) { return set_mode(enabled ? WIFI_MODE_STA : WIFI_MODE_NULL); }
bool begin(const char* ssid, const char* password) {
    if (!ssid || !password ||
        setup::wifi_credentials_error(ssid, password) != setup::WifiCredentialError::None)
        return false;
    if ((mode() & WIFI_MODE_STA) == 0 && !enable_station(true)) return false;
    wifi_config_t config{};
    std::memcpy(config.sta.ssid, ssid, std::strlen(ssid));
    std::memcpy(config.sta.password, password, std::strlen(password));
    config.sta.pmf_cfg.capable         = true;
    config.sta.threshold.authmode      = password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    const auto              configured = esp_wifi_set_config(WIFI_IF_STA, &config);
    volatile unsigned char* bytes      = reinterpret_cast<volatile unsigned char*>(&config);
    for (size_t i = 0; i < sizeof(config); ++i) bytes[i] = 0;
    return configured == ESP_OK && esp_wifi_connect() == ESP_OK;
}
Address address() {
    esp_netif_ip_info_t info{};
    if (!station || !esp_netif_is_netif_up(station) ||
        esp_netif_get_ip_info(station, &info) != ESP_OK)
        return {};
    return {info.ip.addr};
}
bool associated() { return station && esp_netif_is_netif_up(station); }
bool connected() { return static_cast<uint32_t>(address()) != 0; }
bool set_sleep(bool enabled) {
    return esp_wifi_set_ps(enabled ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE) == ESP_OK;
}
} // namespace supramatic::wifi
