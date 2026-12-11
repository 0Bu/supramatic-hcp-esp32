// SPDX-License-Identifier: MIT
#pragma once
#include "esp_err.h"
#include <cstdint>
#include <cstring>
#ifndef CONFIG_LWIP_IPV6
#define CONFIG_LWIP_IPV6 1
#endif
#define CONFIG_LWIP_IPV6_NUM_ADDRESSES 6
struct esp_netif_t {};
struct esp_ip4_addr_t {
    uint32_t addr;
};
struct esp_ip6_addr_t {
    uint32_t addr[4];
    uint8_t  zone;
};
struct esp_netif_ip_info_t {
    esp_ip4_addr_t ip, netmask, gw;
};
enum esp_netif_dhcp_status_t {
    ESP_NETIF_DHCP_INIT,
    ESP_NETIF_DHCP_STARTED,
    ESP_NETIF_DHCP_STOPPED
};
constexpr int ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED = 0x5001;
esp_netif_t*  esp_netif_get_handle_from_ifkey(const char*);
bool          esp_netif_is_netif_up(esp_netif_t*);
esp_err_t     esp_netif_get_ip_info(esp_netif_t*, esp_netif_ip_info_t*);
int           esp_netif_get_all_preferred_ip6(esp_netif_t*, esp_ip6_addr_t[]);
enum esp_ip6_addr_type_t {
    ESP_IP6_ADDR_IS_UNKNOWN,
    ESP_IP6_ADDR_IS_GLOBAL,
    ESP_IP6_ADDR_IS_LINK_LOCAL,
    ESP_IP6_ADDR_IS_UNIQUE_LOCAL
};
inline esp_ip6_addr_type_t esp_netif_ip6_get_addr_type(esp_ip6_addr_t* addr) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(addr->addr);
    if ((bytes[0] & 0xe0U) == 0x20U) return ESP_IP6_ADDR_IS_GLOBAL;
    if ((bytes[0] & 0xfeU) == 0xfcU) return ESP_IP6_ADDR_IS_UNIQUE_LOCAL;
    if (bytes[0] == 0xfeU && (bytes[1] & 0xc0U) == 0x80U) return ESP_IP6_ADDR_IS_LINK_LOCAL;
    return ESP_IP6_ADDR_IS_UNKNOWN;
}
inline esp_ip6_addr_t test_ip6_address(uint8_t first, uint8_t second) {
    esp_ip6_addr_t address{};
    const uint8_t  prefix[] = {first, second};
    std::memcpy(address.addr, prefix, sizeof(prefix));
    return address;
}
esp_err_t      esp_netif_dhcpc_get_status(esp_netif_t*, esp_netif_dhcp_status_t*);
esp_err_t      esp_netif_dhcpc_start(esp_netif_t*);
int            esp_netif_get_netif_impl_index(esp_netif_t*);
inline uint8_t ip4_addr1(const esp_ip4_addr_t* ip) { return ip->addr; }
inline uint8_t ip4_addr2(const esp_ip4_addr_t* ip) { return ip->addr >> 8; }
inline uint8_t ip4_addr3(const esp_ip4_addr_t* ip) { return ip->addr >> 16; }
inline uint8_t ip4_addr4(const esp_ip4_addr_t* ip) { return ip->addr >> 24; }
