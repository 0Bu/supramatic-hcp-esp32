// SPDX-License-Identifier: AGPL-3.0-only
// Station selection/authentication policy adapted from Daikin and Tesla; see docs/REUSE.md.
#include "esp_wifi.h"
#include <cstring>

extern "C" esp_err_t __real_esp_wifi_set_config(wifi_interface_t interface, wifi_config_t* config);

// The project and CHIP build fresh station configurations. Apply the same policy at their
// shared SDK boundary, before association, without modifying either pinned vendor tree.
extern "C" esp_err_t __wrap_esp_wifi_set_config(wifi_interface_t interface, wifi_config_t* config) {
    if (interface != WIFI_IF_STA || config == nullptr)
        return __real_esp_wifi_set_config(interface, config);
    wifi_config_t next         = *config;
    next.sta.scan_method       = WIFI_ALL_CHANNEL_SCAN;
    next.sta.sort_method       = WIFI_CONNECT_AP_BY_SIGNAL;
    next.sta.failure_retry_cnt = 3;
    next.sta.sae_pwe_h2e       = WPA3_SAE_PWE_BOTH;
    // Preserve explicit BSSID/channel requests, PMF, authentication limits and credential bytes.
    const auto     result = __real_esp_wifi_set_config(interface, &next);
    volatile auto* bytes  = reinterpret_cast<volatile unsigned char*>(&next);
    for (size_t i = 0; i < sizeof(next); ++i) bytes[i] = 0;
    return result;
}
