// SPDX-License-Identifier: MIT
// Nonblocking owner adaptation of the Daikin/Tesla LAN watchdog; see docs/REUSE.md.
#include "network_health.hpp"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_heap_caps.h"
#include "ping/ping_sock.h"
#include <atomic>
#include <cstdio>
#include <cstring>

namespace supramatic::network {
namespace {
Snapshot              state;
LeaseWatch            lease_watch;
LinkWatch             link_watch;
esp_ping_handle_t     ping{};
std::atomic<uint32_t> result{};
uint32_t              epoch{}, gateway{};
uint64_t              next_sample{}, next_probe{}, probe_deadline{};
bool                  had_lease{}, service_fault{};
uint32_t              lease_generation{}, association_generation{};
uint8_t               last_bssid[6]{};
constexpr uint32_t    reply_bit = 1, done_bit = 2;
void                  ping_result(void* tag, uint32_t bits) {
    const auto generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tag));
    auto       current = result.load(std::memory_order_acquire);
    while (generation && (current >> 2) == generation &&
           !result.compare_exchange_weak(current, current | bits, std::memory_order_acq_rel,
                                                          std::memory_order_acquire)) {}
}
void stop_probe() {
    // IDF deletes its task asynchronously. Tags are integers, never frame/object pointers;
    // a late callback cannot publish into a later probe, even after a cancelled session.
    result.store(0, std::memory_order_release);
    if (ping) {
        (void)esp_ping_stop(ping);
        // A failed SDK deletion retains ownership. Never allocate a replacement while the
        // previous session is still live; integer callback tags remain invalidated above.
        if (esp_ping_delete_session(ping) == ESP_OK) ping = nullptr;
    }
}
Recovery probe_finished(uint64_t now, Probe outcome) {
    ++state.probes;
    state.probe       = outcome;
    state.probe_at_ms = now;
    if (outcome == Probe::Reachable)
        state.gateway_verified = true;
    else
        ++state.probe_failures;
    return link_watch.observe(outcome, state.gateway_verified, service_fault);
}
} // namespace
const Snapshot& snapshot() { return state; }
void            suspend() {
    stop_probe();
    lease_watch            = {};
    link_watch             = {};
    state.probe            = Probe::Unknown;
    state.gateway_verified = false;
}
bool start_dhcp() {
    auto* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif || !esp_netif_is_netif_up(netif)) return false;
    const auto error = esp_netif_dhcpc_start(netif);
    return error == ESP_OK || error == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED;
}
void recovery_result(Recovery recovery, bool accepted) {
    if (recovery.action == Action::None) return;
    state.recovery = recovery.reason;
    if (!accepted) {
        ++state.recovery_failures;
        return;
    }
    ++state.recovery_requests;
    if (recovery.action == Action::StartDhcp) ++state.dhcp_restarts;
}
Recovery poll(uint64_t now, const Control& control) {
    service_fault = control.service_fault;
    // Cancellation is immediate even between the one-second SDK samples.
    if (control.blocked || !control.lease || !control.allow_probe) {
        stop_probe();
        link_watch = {};
        next_probe = now + 30000;
    }
    if (control.blocked) lease_watch = {};
    if (now < next_sample) return {};
    next_sample = now + 1000;
    if (control.disconnect_reason) state.last_disconnect_reason = control.disconnect_reason;
    auto*               netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip{};
    const bool          ip_known = netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK;
    state.associated             = netif && esp_netif_is_netif_up(netif);
    state.lease                  = control.lease && state.associated && ip_known && ip.ip.addr != 0;
    wifi_ap_record_t ap{};
    if (state.lease && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        state.rssi    = ap.rssi;
        state.channel = ap.primary;
        std::memcpy(state.ssid, ap.ssid, sizeof(state.ssid) - 1);
        // As in Tesla, report the newest generation advertised by the access point.
        state.wifi_standard = ap.phy_11ax   ? "Wi-Fi 6"
                              : ap.phy_11ac ? "Wi-Fi 5"
                              : ap.phy_11n  ? "Wi-Fi 4"
                              : ap.phy_11g  ? "802.11g"
                              : ap.phy_11b  ? "802.11b"
                                            : nullptr;
        if (std::memcmp(last_bssid, ap.bssid, sizeof(last_bssid)) != 0) {
            std::memcpy(last_bssid, ap.bssid, sizeof(last_bssid));
            // The AP MAC address is available on physical USB only.
            std::printf("WIFI_LINK rssi=%d channel=%u bssid=%02X:%02X:%02X:%02X:%02X:%02X\n",
                        state.rssi, static_cast<unsigned>(state.channel), ap.bssid[0], ap.bssid[1],
                        ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5]);
        }
    } else {
        state.rssi          = 0;
        state.channel       = 0;
        state.ssid[0]       = '\0';
        state.wifi_standard = nullptr;
    }
    if (had_lease && !state.lease) ++state.lease_losses;
    state.leases               = control.leases;
    state.reconnects           = control.leases ? control.leases - 1 : 0;
    had_lease                  = state.lease;
    const auto current_gateway = state.lease ? ip.gw.addr : 0;
    if (current_gateway != gateway || control.leases != lease_generation ||
        control.association != association_generation) {
        lease_generation       = control.leases;
        association_generation = control.association;
        gateway                = current_gateway;
        stop_probe();
        state.gateway_verified = false;
        state.probe            = Probe::Unknown;
        state.probe_at_ms      = 0;
        link_watch             = {};
        next_probe             = now + 30000;
    }
    bool has_global_ip6 = false;
#if CONFIG_LWIP_IPV6
    if (state.associated && !state.lease) {
        esp_ip6_addr_t ip6{};
        if (esp_netif_get_ip6_global(netif, &ip6) == ESP_OK &&
            (ip6.addr[0] | ip6.addr[1] | ip6.addr[2] | ip6.addr[3]) != 0)
            has_global_ip6 = true;
    }
#endif
    esp_netif_dhcp_status_t dhcp{};
    const bool dhcp_known = netif && esp_netif_dhcpc_get_status(netif, &dhcp) == ESP_OK;
    // A routable IPv6 address (SLAAC/ULA) satisfies station IP connectivity on IPv6-only networks
    // without breaking DHCPv4 recovery on IPv4-only routers where CHIP only creates link-local.
    const auto recovery =
        lease_watch.observe(now, state.associated, state.lease || has_global_ip6,
                            !dhcp_known || dhcp == ESP_NETIF_DHCP_STARTED, control.attempting,
                            control.association, control.blocked);
    if (recovery.action != Action::None) return recovery;
    if (control.blocked || !control.allow_probe || !state.lease) return {};
    if (ping) {
        const auto observed = result.load(std::memory_order_acquire);
        if ((observed & done_bit) || now >= probe_deadline) {
            const auto outcome = observed & reply_bit  ? Probe::Reachable
                                 : observed & done_bit ? Probe::Silent
                                                       : Probe::Unavailable;
            stop_probe();
            return probe_finished(now, outcome);
        }
        return {};
    }
    if (now < next_probe) return {};
    next_probe          = now + 30000;
    constexpr auto caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    if (!gateway || heap_caps_get_free_size(caps) < 8192 ||
        heap_caps_get_largest_free_block(caps) < 4096)
        return probe_finished(now, Probe::Unavailable);
    esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
    config.count             = 3;
    config.timeout_ms        = 750;
    config.interval_ms       = 250;
    config.data_size         = 8;
    config.task_stack_size   = 3072;
    config.interface         = esp_netif_get_netif_impl_index(netif);
    IP_ADDR4(&config.target_addr, ip4_addr1(&ip.gw), ip4_addr2(&ip.gw), ip4_addr3(&ip.gw),
             ip4_addr4(&ip.gw));
    epoch = (epoch + 1) & 0x3fffffff;
    if (!epoch) epoch = 1;
    result.store(epoch << 2, std::memory_order_release);
    esp_ping_callbacks_t callbacks{};
    callbacks.cb_args         = reinterpret_cast<void*>(static_cast<uintptr_t>(epoch));
    callbacks.on_ping_success = [](esp_ping_handle_t, void* tag) { ping_result(tag, reply_bit); };
    callbacks.on_ping_end     = [](esp_ping_handle_t, void* tag) { ping_result(tag, done_bit); };
    esp_ping_handle_t created{};
    if (esp_ping_new_session(&config, &callbacks, &created) != ESP_OK || !created) {
        result.store(0, std::memory_order_release);
        return probe_finished(now, Probe::Unavailable);
    }
    ping = created;
    if (esp_ping_start(ping) != ESP_OK) {
        stop_probe();
        return probe_finished(now, Probe::Unavailable);
    }
    probe_deadline = now + 5000;
    return {};
}
} // namespace supramatic::network
