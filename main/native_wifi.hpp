// SPDX-License-Identifier: MIT
#pragma once
#include "esp_netif.h"
#include "esp_wifi.h"
#include <cstdint>
namespace supramatic::wifi {
struct Address {
    uint32_t value{};
    explicit operator uint32_t() const { return value; }
    unsigned operator[](unsigned index) const { return (value >> (8 * index)) & 255; }
};
bool        initialize();
bool        begin(const char* ssid, const char* password);
bool        enable_station(bool enabled);
wifi_mode_t mode();
bool        associated();
bool        connected();
Address     address();
bool        set_sleep(bool enabled);
} // namespace supramatic::wifi
