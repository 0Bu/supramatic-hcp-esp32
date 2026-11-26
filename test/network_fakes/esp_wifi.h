// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "esp_err.h"
#include <cstdint>
struct wifi_ap_record_t {
    int8_t  rssi;
    uint8_t primary, bssid[6];
    uint8_t ssid[33]{};
    bool    phy_11b{}, phy_11g{}, phy_11n{}, phy_11ac{}, phy_11ax{};
};
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t*);
