// SPDX-License-Identifier: AGPL-3.0-only
#include "esp_wifi.h"
#include <cassert>
#include <cstdio>
#include <cstring>
namespace {
wifi_config_t    received;
wifi_config_t*   input{};
wifi_interface_t selected{};
esp_err_t        result{};
unsigned         calls{};
bool             copied{};
} // namespace
extern "C" esp_err_t __real_esp_wifi_set_config(wifi_interface_t interface, wifi_config_t* config) {
    ++calls;
    selected = interface;
    copied   = config && config != input;
    if (config) received = *config;
    return result;
}
extern "C" esp_err_t __wrap_esp_wifi_set_config(wifi_interface_t, wifi_config_t*);
int                  main() {
    wifi_config_t original;
    std::memset(&original, 0x5a, sizeof(original));
    original.sta.scan_method       = WIFI_FAST_SCAN;
    original.sta.sort_method       = WIFI_CONNECT_AP_BY_SECURITY;
    original.sta.failure_retry_cnt = 0;
    original.sta.sae_pwe_h2e       = WPA3_SAE_PWE_HUNT_AND_PECK;
    original.sta.bssid_set         = true;
    original.sta.pmf_cfg           = {true, true};
    const auto saved               = original;
    input                          = &original;
    result                         = ESP_OK;
    assert(__wrap_esp_wifi_set_config(WIFI_IF_STA, input) == ESP_OK && copied);
    auto expected                  = saved;
    expected.sta.scan_method       = WIFI_ALL_CHANNEL_SCAN;
    expected.sta.sort_method       = WIFI_CONNECT_AP_BY_SIGNAL;
    expected.sta.failure_retry_cnt = 3;
    expected.sta.sae_pwe_h2e       = WPA3_SAE_PWE_BOTH;
    assert(std::memcmp(&received, &expected, sizeof(expected)) == 0);
    assert(std::memcmp(&original, &saved, sizeof(saved)) == 0);
    result = ESP_FAIL;
    assert(__wrap_esp_wifi_set_config(WIFI_IF_STA, input) == ESP_FAIL);
    assert(std::memcmp(&original, &saved, sizeof(saved)) == 0);
    assert(__wrap_esp_wifi_set_config(WIFI_IF_AP, input) == ESP_FAIL && !copied);
    assert(selected == WIFI_IF_AP && std::memcmp(&received, &saved, sizeof(saved)) == 0);
    assert(__wrap_esp_wifi_set_config(WIFI_IF_STA, nullptr) == ESP_FAIL);
    assert(calls == 4);
    std::puts("Station policy: both SDK callers receive strongest-AP/retry/SAE policy; "
                                                "credentials, explicit AP, PMF, input and errors preserved");
}
