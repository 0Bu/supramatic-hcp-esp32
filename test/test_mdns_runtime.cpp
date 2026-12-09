// SPDX-License-Identifier: MIT
#include "logic/light_target.hpp"
// Actual discovery refresh and LAN HTTP guard, compiled against pinned API shapes.
#include "logic/door_card_name.hpp"
#include "logic/setup_config.hpp"
#include "logic/lan_session.hpp"
#include "logic/network_watch.hpp"
#include "esp_http_server.h"
#include "mdns.h"
#include <cstdio>
#include "logic/homekit_qr.hpp"
#include <cassert>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <string>
using namespace supramatic::setup;
using supramatic::DoorCommandReceipt;
using supramatic::LightControlStatus;
namespace {
std::string name = "supramatic-hcp-esp32-ABCDEF123456", host;
bool        ap_peer{}, published{}, delegated{}, read_failure{}, add_failure{}, delegate_failure{};
#if CONFIG_SUPRAMATIC_MATTER_SETUP
bool matter_delegate_failure{};
#endif
unsigned reads{}, adds{}, delegates{}, updates{}, clears{}, removes{}, service_removes{},
    matter_delegates{};
uint32_t    delegated_ip{};
std::string console;
std::string setup_output;
} // namespace
namespace supramatic::diagnostics {
int print(const char* format, ...) {
    char    line[160]{};
    va_list args;
    va_start(args, format);
    const int count = std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    console += line;
    return count;
}
} // namespace supramatic::diagnostics
namespace diagnostics = supramatic::diagnostics;
void      setup_usb_line(const char* line) { setup_output += std::string(line) + "\n"; }
esp_err_t mdns_hostname_get(char* output) {
    ++reads;
    if (read_failure) return ESP_FAIL;
    std::snprintf(output, MDNS_NAME_BUF_LEN, "%s", name.c_str());
    return ESP_OK;
}
bool mdns_hostname_exists(const char* hostname) {
    assert(std::string(hostname) == DEVICE_MDNS_LABEL);
    return delegated;
}
esp_err_t mdns_delegate_hostname_add(const char* hostname, const mdns_ip_addr_t* address) {
    assert(std::string(hostname) == DEVICE_MDNS_LABEL && !delegated && address && !address->next);
    assert(address->addr.type == ESP_IPADDR_TYPE_V4);
    ++delegates;
    if (delegate_failure) return ESP_FAIL;
    delegated    = true;
    delegated_ip = address->addr.u_addr.ip4.addr;
    return ESP_OK;
}
esp_err_t mdns_delegate_hostname_set_address(const char* hostname, const mdns_ip_addr_t* address) {
    assert(std::string(hostname) == DEVICE_MDNS_LABEL && delegated);
    if (!address) {
        ++clears;
        if (delegate_failure) return ESP_FAIL;
        delegated_ip = 0;
        return ESP_OK;
    }
    assert(!address->next && address->addr.type == ESP_IPADDR_TYPE_V4);
    ++updates;
    if (delegate_failure) return ESP_FAIL;
    delegated_ip = address->addr.u_addr.ip4.addr;
    return ESP_OK;
}
esp_err_t mdns_delegate_hostname_remove(const char* hostname) {
    assert(std::string(hostname) == DEVICE_MDNS_LABEL);
    ++removes;
    delegated = published = false;
    return ESP_OK;
}
bool mdns_service_exists(const char* service, const char* proto, const char* hostname) {
    assert(std::string(service) == "_http" && std::string(proto) == "_tcp" &&
           std::string(hostname) == DEVICE_MDNS_LABEL);
    return published;
}
esp_err_t mdns_service_add_for_host(const char* instance, const char* service, const char* proto,
                                    const char* hostname, uint16_t port, void* txt, size_t count) {
    assert(!instance && std::string(service) == "_http" && std::string(proto) == "_tcp" &&
           std::string(hostname) == DEVICE_MDNS_LABEL && port == 80 && !txt && count == 0);
    ++adds;
    if (add_failure) return ESP_FAIL;
    published = true;
    return ESP_OK;
}
esp_err_t mdns_service_remove_for_host(const char* instance, const char* service, const char* proto,
                                       const char* hostname) {
    assert(!instance && std::string(service) == "_http" && std::string(proto) == "_tcp" &&
           std::string(hostname) == DEVICE_MDNS_LABEL);
    ++service_removes;
    published = false;
    return ESP_OK;
}
int  httpd_req_to_sockfd(httpd_req_t*) { return 1; }
bool setup_socket_peer(int descriptor) {
    assert(descriptor == 1);
    return ap_peer;
}
size_t httpd_req_get_hdr_value_len(httpd_req_t*, const char* key) {
    assert(std::string(key) == "Host");
    return host.size();
}
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t*, const char*, char* output, size_t capacity) {
    assert(host.size() < capacity);
    std::memcpy(output, host.data(), host.size());
    output[host.size()] = 0;
    return ESP_OK;
}
#if CONFIG_SUPRAMATIC_MATTER_SETUP
namespace supramatic::matter_setup {
bool add_mdns_delegate_hostname(const char* hostname, uint32_t ipv4) {
    assert(std::string(hostname) == DEVICE_MDNS_LABEL && !delegated && ipv4 != 0);
    ++matter_delegates;
    if (matter_delegate_failure) return false;
    delegated    = true;
    delegated_ip = ipv4;
    return true;
}
} // namespace supramatic::matter_setup
namespace matter_setup = supramatic::matter_setup;
#endif
#include "mdns_methods.inc"
int main() {
    constexpr uint32_t ip = 0x070200c0;
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    // Matter builds pre-register DEVICE_MDNS_LABEL in initialize_mdns() before CHIP starts.
    delegated = true;
#endif
    refresh_mdns(0, false, 0);
    assert(reads == 0);
    refresh_mdns(1, true, ip);
    assert(reads == 1 && adds == 1 && published);
    assert(std::string(network_name.hostname) == DEVICE_MDNS_NAME);
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    assert(delegated_ip == ip && delegates == 0 && matter_delegates == 0 && updates == 1);
#else
    assert(delegated_ip == ip && delegates == 1 && matter_delegates == 0 && updates == 0);
#endif
    refresh_mdns(500, true, ip);
    assert(reads == 1);
    refresh_mdns(1001, true, ip);
    assert(reads == 2 && adds == 1);
    name = "020000000001"; // CHIP changes its primary hostname without changing the UI alias.
    refresh_mdns(2001, true, ip);
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    assert(std::string(network_name.hostname) == DEVICE_MDNS_NAME && delegates == 0 &&
           matter_delegates == 0);
#else
    assert(std::string(network_name.hostname) == DEVICE_MDNS_NAME && delegates == 1);
#endif
    read_failure = true;
    refresh_mdns(3001, true, ip);
    assert(!network_name.hostname[0]);
    read_failure     = false;
    delegate_failure = true;
    refresh_mdns(4001, true, ip + 1);
    assert(!network_name.hostname[0]);
    delegate_failure = false;
    published        = false;
    add_failure      = true;
    refresh_mdns(5001, true, ip + 1);
    assert(!published);
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    assert(delegated_ip == ip + 1 && updates == 3 && delegates == 0);
#else
    assert(delegated_ip == ip + 1 && updates == 2 && delegates == 1);
#endif
    add_failure = false;
    refresh_mdns(6001, true, ip + 1);
    assert(published);
    delegated = published = false; // Simulated missing delegate (e.g. responder restart).
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    matter_delegate_failure = true;
    refresh_mdns(7001, true, ip + 1);
    assert(!delegated && !published && matter_delegates == 1 && delegates == 0 &&
           !network_name.hostname[0]);
    refresh_mdns(7501, true, ip + 1); // Recovers only after retry interval expires.
    assert(!network_name.hostname[0] && matter_delegates == 1);
    matter_delegate_failure = false;
    refresh_mdns(8002, true, ip + 1);
    assert(delegated && published && matter_delegates == 2 && delegates == 0 &&
           std::string(network_name.hostname) == DEVICE_MDNS_NAME);
#else
    refresh_mdns(7001, true, ip + 1);
    assert(delegated && published && delegates == 2 && matter_delegates == 0);
#endif
    View view{};
    view.connected    = true;
    view.lan_token[0] = 'a';
    std::strcpy(view.ip, "192.0.2.7");
    std::strcpy(view.hostname, network_name.hostname);
    httpd_req_t request;
    for (const auto* valid :
         {"192.0.2.7", "192.0.2.7:80", DEVICE_MDNS_NAME, "SUPRAMATIC-HCP-ESP32.LOCAL.:80"}) {
        host = valid;
        assert(lan_ui(&request, view));
    }
    for (const auto* invalid :
         {"example.invalid", "192.0.2.7.attacker.test", "supramatic-hcp-esp32-000000000000.local",
          "supramatic-hcp-esp32.local:8080", "supramatic-hcp-esp32.local.evil.test"}) {
        host = invalid;
        assert(!lan_ui(&request, view));
    }
    host = std::string(view.hostname) + std::string("\0evil", 5);
    assert(!lan_ui(&request, view));
    host           = view.hostname;
    view.connected = false;
    assert(!lan_ui(&request, view));
    view.connected    = true;
    view.lan_token[0] = 0;
    assert(!lan_ui(&request, view));
    refresh_mdns(9002, false, 0);
    assert(!network_name.hostname[0] && delegated && !published && delegated_ip == 0);
    assert(removes == 0 && service_removes == 1 && clears == 1);
    delegate_failure = true;
    refresh_mdns(10002, true, ip);
    assert(!network_name.hostname[0]);
    delegate_failure = false;
    refresh_mdns(11002, true, ip);
    assert(std::string(network_name.hostname) == DEVICE_MDNS_NAME && delegated_ip == ip);
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    assert(delegates == 0 && matter_delegates == 2);
#endif
    view              = {};
    view.connected    = true;
    view.hap_ready    = true;
    view.matter       = "commissioning";
    view.lan_token[0] = 'a';
    std::strcpy(view.hostname, DEVICE_MDNS_NAME);
    announce_lan(view);
    assert(console.empty()); // An association/IP lease before Matter completion is insufficient.
    view.matter = "awaiting_homekit";
    for (int blocked = 0; blocked < 5; ++blocked) {
        view.fault        = blocked == 0;
        view.pending      = blocked == 1;
        view.hap_ready    = blocked != 2;
        view.lan_token[0] = blocked == 4 ? 0 : 'a';
        std::strcpy(view.hostname, blocked == 3 ? "" : DEVICE_MDNS_NAME);
        announce_lan(view);
        assert(console.empty());
    }
    view.hap_ready    = true;
    view.lan_token[0] = 'a';
    std::strcpy(view.hostname, DEVICE_MDNS_NAME);
    announce_lan(view);
    assert(console == std::string("SETUP_LAN url=") + DEVICE_UI_URL + "\n");
    const auto first = console;
    announce_lan(view);
    assert(console == first);
    view.connected = false;
    announce_lan(view);
    assert(console == first);
    view.connected = true;
    announce_lan(view);
    assert(console == first + first);
    // The setup card is fed only by owner snapshots and physical-USB pairing material.
    view.wifi_saved = true;
    std::strcpy(view.code, "24681357");
    std::strcpy(view.setup_id, "ABCD");
    view.matter = "commissioning";
    announce_setup(view);
    assert(setup_output.find("ready=0 error=0") != std::string::npos);
    assert(setup_output.find("HOMEKIT_SETUP") == std::string::npos);
    view.matter = "awaiting_homekit";
    announce_setup(view);
    assert(setup_output.find("ready=1 error=0") != std::string::npos);
    assert(setup_output.find("HOMEKIT_SETUP payload=X-HM://") != std::string::npos);
    assert(setup_output.find("code=246-81-357") != std::string::npos);
    const auto first_setup = setup_output;
    announce_setup(view);
    assert(setup_output == first_setup);
    std::strcpy(view.code, "13572468");
    announce_setup(view);
    assert(setup_output.find("code=135-72-468") != std::string::npos);
    setup_output.clear();
    view.paired = 1;
    announce_setup(view);
    assert(setup_output.find("paired=1 confirmed=0 restored=0") != std::string::npos);
    assert(setup_output.find("HOMEKIT_SETUP") == std::string::npos);
    view.homekit_confirmed = true;
    announce_setup(view);
    assert(setup_output.find("paired=1 confirmed=1 restored=0") != std::string::npos);
    view.homekit_confirmed = false;
    view.homekit_restored  = true;
    announce_setup(view);
    assert(setup_output.find("paired=1 confirmed=0 restored=1") != std::string::npos);
    setup_output.clear();
    view.uptime += 3000;
    announce_setup(view);
    assert(!setup_output.empty() && setup_output.find("HOMEKIT_SETUP") == std::string::npos);
    view.paired           = 0;
    view.homekit_restored = false;
    view.fault            = true;
    setup_output.clear();
    announce_setup(view);
    assert(setup_output.find("ready=0 error=1") != std::string::npos);
    assert(setup_output.find("HOMEKIT_SETUP") == std::string::npos);
    // The native default profile uses the fixed label as its primary name, not a delegate.
    network_name                  = {};
    name                          = DEVICE_MDNS_LABEL;
    const auto previous_delegates = delegates;
    refresh_mdns(0, true, 0x0101A8C0);
    assert(network_name.registered && !network_name.delegated && delegates == previous_delegates);
    assert(std::strcmp(network_name.hostname, DEVICE_MDNS_NAME) == 0);
    std::puts("Production mDNS: fixed UI alias, DHCP/restart recovery, Host guards and "
              "post-commissioning link timing passed");
}
