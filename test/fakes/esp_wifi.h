// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "esp_err.h"
#include <cstdint>
enum wifi_interface_t { WIFI_IF_STA, WIFI_IF_AP };
enum wifi_scan_method_t { WIFI_FAST_SCAN, WIFI_ALL_CHANNEL_SCAN };
enum wifi_sort_method_t { WIFI_CONNECT_AP_BY_SIGNAL, WIFI_CONNECT_AP_BY_SECURITY };
enum wifi_sae_pwe_method_t {
    WPA3_SAE_PWE_UNSPECIFIED,
    WPA3_SAE_PWE_HUNT_AND_PECK,
    WPA3_SAE_PWE_HASH_TO_ELEMENT,
    WPA3_SAE_PWE_BOTH
};
struct wifi_sta_config_t {
    uint8_t               ssid[32], password[64];
    wifi_scan_method_t    scan_method;
    wifi_sort_method_t    sort_method;
    uint8_t               failure_retry_cnt;
    wifi_sae_pwe_method_t sae_pwe_h2e;
    bool                  bssid_set;
    uint8_t               bssid[6], channel;
    struct {
        int    authmode;
        int8_t rssi;
    } threshold;
    struct {
        bool capable, required;
    } pmf_cfg;
};
union wifi_config_t {
    wifi_sta_config_t sta;
    uint8_t           ap[sizeof(wifi_sta_config_t)];
};
