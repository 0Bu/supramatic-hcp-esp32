// SPDX-License-Identifier: MIT
#pragma once
#include "esp_err.h"
#include <cstdint>
#ifndef CONFIG_LWIP_IPV6
#define CONFIG_LWIP_IPV6 1
#endif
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
constexpr int  ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED = 0x5001;
esp_netif_t*   esp_netif_get_handle_from_ifkey(const char*);
bool           esp_netif_is_netif_up(esp_netif_t*);
esp_err_t      esp_netif_get_ip_info(esp_netif_t*, esp_netif_ip_info_t*);
esp_err_t      esp_netif_get_ip6_global(esp_netif_t*, esp_ip6_addr_t*);
esp_err_t      esp_netif_dhcpc_get_status(esp_netif_t*, esp_netif_dhcp_status_t*);
esp_err_t      esp_netif_dhcpc_start(esp_netif_t*);
int            esp_netif_get_netif_impl_index(esp_netif_t*);
inline uint8_t ip4_addr1(const esp_ip4_addr_t* ip) { return ip->addr; }
inline uint8_t ip4_addr2(const esp_ip4_addr_t* ip) { return ip->addr >> 8; }
inline uint8_t ip4_addr3(const esp_ip4_addr_t* ip) { return ip->addr >> 16; }
inline uint8_t ip4_addr4(const esp_ip4_addr_t* ip) { return ip->addr >> 24; }
