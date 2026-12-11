// SPDX-License-Identifier: MIT
#pragma once
#include "esp_netif.h"

namespace supramatic::network {
enum class LinkLocal { Exclude, Include };

inline bool has_preferred_ipv6(esp_netif_t* netif, LinkLocal link_local) {
#if CONFIG_LWIP_IPV6
    // IDF's global-only getter omits unique-local addresses. The list API writes
    // up to the configured per-interface slot count and skips tentative addresses.
    esp_ip6_addr_t addresses[CONFIG_LWIP_IPV6_NUM_ADDRESSES]{};
    const int      count = esp_netif_get_all_preferred_ip6(netif, addresses);
    for (int i = 0; i < count; ++i) {
        const auto type = esp_netif_ip6_get_addr_type(&addresses[i]);
        if (type == ESP_IP6_ADDR_IS_GLOBAL || type == ESP_IP6_ADDR_IS_UNIQUE_LOCAL ||
            (link_local == LinkLocal::Include && type == ESP_IP6_ADDR_IS_LINK_LOCAL))
            return true;
    }
#else
    (void)netif;
    (void)link_local;
#endif
    return false;
}
} // namespace supramatic::network
