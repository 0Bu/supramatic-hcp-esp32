// SPDX-License-Identifier: MIT
// Actual nonblocking adapter against clock, netif, ping and allocation failure controls.
#include "network_health.hpp"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_heap_caps.h"
#include "ping/ping_sock.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace supramatic::network;
namespace {
esp_netif_t                 interface;
bool                        available{}, up{}, new_fail{}, start_fail{};
bool                        delete_fail{};
esp_netif_ip_info_t         ip{};
std::vector<esp_ip6_addr_t> preferred_ip6;
esp_netif_dhcp_status_t     dhcp = ESP_NETIF_DHCP_STOPPED;
unsigned                    dhcp_calls{}, ap_calls{}, creates{}, ip6_samples{};
size_t                      free_heap = 64000, largest = 32000;
uint64_t                    now{};
Control                     control;
struct Session {
    esp_ping_handle_t    handle;
    esp_ping_callbacks_t callbacks;
    bool                 stopped{}, deleted{};
};
std::vector<Session> sessions;
Session&             find(esp_ping_handle_t h) {
    for (auto& session : sessions)
        if (session.handle == h) return session;
    assert(false);
    return sessions.front();
}
Recovery tick(uint64_t advance = 1000) {
    now += advance;
    return poll(now, control);
}
void no_action(Recovery action) { assert(action.action == Action::None); }
void advance(unsigned seconds) {
    while (seconds--) no_action(tick());
}
void next_probe() {
    const auto count = sessions.size();
    for (int i = 0; i < 40 && sessions.size() == count; ++i) no_action(tick());
    assert(sessions.size() == count + 1);
}
Recovery finish(bool replied) {
    const auto s = sessions.back();
    if (replied) s.callbacks.on_ping_success(s.handle, s.callbacks.cb_args);
    s.callbacks.on_ping_end(s.handle, s.callbacks.cb_args);
    return tick();
}
} // namespace
esp_netif_t* esp_netif_get_handle_from_ifkey(const char* key) {
    assert(std::strcmp(key, "WIFI_STA_DEF") == 0);
    return available ? &interface : nullptr;
}
bool esp_netif_is_netif_up(esp_netif_t* n) {
    assert(n == &interface);
    return up;
}
esp_err_t esp_netif_get_ip_info(esp_netif_t* n, esp_netif_ip_info_t* out) {
    assert(n == &interface);
    *out = ip;
    return ESP_OK;
}
int esp_netif_get_all_preferred_ip6(esp_netif_t* n, esp_ip6_addr_t out[]) {
    assert(n == &interface && up);
    ++ip6_samples;
    assert(preferred_ip6.size() <= CONFIG_LWIP_IPV6_NUM_ADDRESSES);
    for (size_t i = 0; i < preferred_ip6.size(); ++i) out[i] = preferred_ip6[i];
    return static_cast<int>(preferred_ip6.size());
}
esp_err_t esp_netif_dhcpc_get_status(esp_netif_t*, esp_netif_dhcp_status_t* out) {
    *out = dhcp;
    return ESP_OK;
}
esp_err_t esp_netif_dhcpc_start(esp_netif_t*) {
    ++dhcp_calls;
    dhcp = ESP_NETIF_DHCP_STARTED;
    return ESP_OK;
}
int       esp_netif_get_netif_impl_index(esp_netif_t*) { return 3; }
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t* out) {
    assert(up && ip.ip.addr != 0);
    ++ap_calls;
    *out = {-48, 6, {1, 2, 3, 4, 5, 6}};
    std::memcpy(out->ssid, "Garage Lab", sizeof("Garage Lab"));
    out->phy_11n = true;
    return ESP_OK;
}
size_t heap_caps_get_free_size(unsigned caps) {
    assert(caps == 3);
    return free_heap;
}
size_t heap_caps_get_largest_free_block(unsigned caps) {
    assert(caps == 3);
    return largest;
}
esp_err_t esp_ping_new_session(const esp_ping_config_t* cfg, const esp_ping_callbacks_t* cb,
                               esp_ping_handle_t* out) {
    ++creates;
    assert(cfg->task_stack_size == 3072);
    assert(cfg->count == 3 && cfg->timeout_ms == 750 && cfg->interval_ms == 250);
    assert(cfg->data_size == 8 && cfg->interface == 3 && cfg->target_addr.addr == ip.gw.addr);
    if (new_fail) return ESP_FAIL;
    *out = reinterpret_cast<void*>(static_cast<uintptr_t>(creates * 16));
    sessions.push_back({*out, *cb});
    return ESP_OK;
}
esp_err_t esp_ping_start(esp_ping_handle_t h) {
    (void)find(h);
    return start_fail ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_ping_stop(esp_ping_handle_t h) {
    find(h).stopped = true;
    return ESP_OK;
}
esp_err_t esp_ping_delete_session(esp_ping_handle_t h) {
    auto& s = find(h);
    assert(s.stopped && !s.deleted);
    if (delete_fail) return ESP_FAIL;
    s.deleted = true;
    return ESP_OK;
}
int main() {
    LinkWatch evidence;
    for (int i = 0; i < 10000; ++i) no_action(evidence.observe(Probe::Silent, false));
    assert(evidence.silent == 2);
    no_action(evidence.observe(Probe::Reachable, true));
    no_action(evidence.observe(Probe::Silent, true));
    no_action(evidence.observe(Probe::Unavailable, true));
    no_action(evidence.observe(Probe::Silent, true));
    LeaseWatch stalled;
    no_action(stalled.observe(100, false, false, false, true, 0, false));
    assert(stalled.observe(45100, false, false, false, true, 0, false).reason ==
           Reason::AssociationTimeout);
    no_action(stalled.observe(45101, false, false, false, true, 0, true));
    no_action(stalled.observe(90000, false, false, false, true, 0, false));
    no_action(stalled.observe(134999, false, false, false, true, 0, false));
    assert(stalled.observe(135000, false, false, false, true, 0, false).reason ==
           Reason::AssociationTimeout);
    no_action(poll(now, control));
    assert(ap_calls == 0 && !start_dhcp());
    available = up      = true;
    control.association = 1;
    no_action(tick());
    advance(9);
    auto recovery = tick();
    assert(recovery.action == Action::StartDhcp && recovery.reason == Reason::DhcpStopped);
    assert(start_dhcp() && dhcp_calls == 1);
    recovery_result(recovery, true);
    assert(snapshot().dhcp_restarts == 1);
    advance(49);
    recovery = tick();
    assert(recovery.action == Action::Reassociate && recovery.reason == Reason::LeaseTimeout);
    recovery_result(recovery, false);
    assert(snapshot().recovery_failures == 1);
    control.lease = control.allow_probe = true;
    control.leases                      = 1;
    ip.ip.addr                          = 0x0200000a;
    ip.gw.addr                          = 0x0100000a;
    const auto ip6_before_v4_lease      = ip6_samples;
    no_action(tick());
    assert(ip6_samples == ip6_before_v4_lease);
    next_probe();
    no_action(finish(false));
    next_probe();
    no_action(finish(false)); // An ICMP-blocking router has no positive baseline.
    assert(!snapshot().gateway_verified && snapshot().probe == Probe::Silent);
    next_probe();
    no_action(finish(true));
    assert(snapshot().gateway_verified);
    assert(std::strcmp(snapshot().ssid, "Garage Lab") == 0);
    assert(std::strcmp(snapshot().wifi_standard, "Wi-Fi 4") == 0);
    next_probe();
    no_action(finish(false));
    next_probe();
    recovery = finish(false);
    no_action(recovery);
    recovery_result(recovery, true);
    next_probe();
    const auto cancelled = sessions.back();
    control.blocked      = true;
    no_action(tick(5));
    assert(find(cancelled.handle).deleted);
    control.blocked = false;
    next_probe();
    cancelled.callbacks.on_ping_success(cancelled.handle, cancelled.callbacks.cb_args);
    cancelled.callbacks.on_ping_end(cancelled.handle, cancelled.callbacks.cb_args);
    no_action(finish(false)); // A late callback must not mark the new probe reachable.
    assert(snapshot().probe == Probe::Silent);
    control.lease = false;
    up            = false;
    no_action(tick());
    assert(!snapshot().lease && !snapshot().gateway_verified);
    assert(snapshot().ssid[0] == '\0' && snapshot().wifi_standard == nullptr);
    control.lease = up = true;
    ++control.leases;
    ip.gw.addr = 0x0300000a;
    no_action(tick());
    assert(snapshot().reconnects == 1 && snapshot().lease_losses == 1);
    next_probe();
    no_action(finish(false));
    assert(!snapshot().gateway_verified); // A new gateway needs its own baseline.
    next_probe();
    no_action(finish(true));
    largest    = 4095;
    auto count = creates;
    for (int i = 0; i < 9; ++i) {
        const auto probes = snapshot().probes;
        while (snapshot().probes == probes) no_action(tick());
    }
    assert(creates == count);
    const auto probes = snapshot().probes;
    do {
        recovery = tick();
    } while (snapshot().probes == probes);
    assert(recovery.action == Action::None && creates == count);
    largest             = 32000;
    control.allow_probe = false;
    advance(1);
    control.allow_probe               = true;
    new_fail                          = true;
    const auto failed_creation_probes = snapshot().probes;
    const auto retained_sessions      = sessions.size();
    while (snapshot().probes == failed_creation_probes) no_action(tick());
    assert(snapshot().probe == Probe::Unavailable && sessions.size() == retained_sessions);
    new_fail   = false;
    start_fail = true;
    next_probe();
    start_fail = false;
    assert(sessions.back().deleted && snapshot().probe == Probe::Unavailable);
    next_probe();
    advance(5); // A missing completion is unmeasurable, not a proven silent gateway.
    assert(sessions.back().deleted && snapshot().probe == Probe::Unavailable);
    control.blocked                    = true;
    delete_fail                        = true;
    const auto sessions_before_cleanup = sessions.size();
    no_action(tick());
    assert(sessions.size() == sessions_before_cleanup);
    delete_fail = false;
    no_action(tick());
    control.blocked = false;
    next_probe();
    const auto stopped = sessions.back();
    suspend();
    assert(find(stopped.handle).deleted && snapshot().probe == Probe::Unknown);
    stopped.callbacks.on_ping_success(stopped.handle, stopped.callbacks.cb_args);
    stopped.callbacks.on_ping_end(stopped.handle, stopped.callbacks.cb_args);
    assert(!snapshot().gateway_verified);

    // A preferred GUA or ULA keeps an IPv6-only station associated without an IPv4
    // gateway probe. Link-local alone must still allow DHCPv4 timeout recovery.
    control.lease               = false;
    ip                          = {};
    dhcp                        = ESP_NETIF_DHCP_STARTED;
    up                          = true;
    control.association         = 2;
    const auto probes_before_v6 = creates;
    const auto ip6_before_v6    = ip6_samples;
    const auto link_local       = test_ip6_address(0xfe, 0x80);
    for (const auto& address : {test_ip6_address(0x20, 0x01), test_ip6_address(0xfd, 0x01)}) {
        preferred_ip6 = {link_local, address};
        advance(120);
        assert(creates == probes_before_v6 && !snapshot().lease);
    }
    assert(ip6_samples > ip6_before_v6);
    preferred_ip6 = {link_local};
    no_action(tick());
    advance(59);
    recovery = tick();
    assert(recovery.action == Action::Reassociate && recovery.reason == Reason::LeaseTimeout);

    std::puts("Network health: DHCP stalls, IPv6-only link retention, gateway baseline/change, "
              "silent/blind distinction, cancellation, stale callbacks and bounded allocation "
              "failure passed");
}
