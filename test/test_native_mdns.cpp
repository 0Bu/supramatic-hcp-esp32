// SPDX-License-Identifier: MIT
#include <cassert>
#include <cstring>
#include <string>
#include <cstdio>
constexpr int ESP_OK = 0, ESP_FAIL = -1;
unsigned      initializations{}, names{}, mac_reads{}, delegate_adds{};
int           init_result{}, name_result{}, delegate_result{};
bool          shared_ok = true;
std::string   primary, delegated_name;
int           mdns_init() {
    ++initializations;
    return init_result;
}
int mdns_hostname_set(const char* host) {
    ++names;
    primary = host;
    return name_result;
}
int mdns_delegate_hostname_add(const char* host, const void* addr) {
    assert(addr == nullptr);
    ++delegate_adds;
    delegated_name = host ? host : "";
    return delegate_result;
}
namespace matter_setup {
bool shared_mdns_hostname(char* output, size_t capacity) {
    ++mac_reads;
    assert(capacity >= 13);
    if (!shared_ok) return false;
    std::strcpy(output, "001122334455");
    return true;
}
} // namespace matter_setup
#include "native_mdns.inc"
int main() {
    assert(initialize_mdns());
    assert(initializations == 1 && names == 1);
#if CONFIG_SUPRAMATIC_MATTER_SETUP
    assert(primary == "001122334455" && mac_reads == 1);
    assert(delegate_adds == 1 && delegated_name == "supramatic-hcp-esp32");
    delegate_result = ESP_FAIL;
    assert(!initialize_mdns() && delegate_adds == 2);
    delegate_result = ESP_OK;
    shared_ok       = false;
    assert(!initialize_mdns() && initializations == 2 && names == 2 && delegate_adds == 2);
    shared_ok = true;
#else
    assert(primary == "supramatic-hcp-esp32" && mac_reads == 0 && delegate_adds == 0);
#endif
    init_result               = ESP_FAIL;
    const auto previous       = names;
    const auto prev_delegates = delegate_adds;
    assert(!initialize_mdns() && names == previous && delegate_adds == prev_delegates);
    init_result = ESP_OK;
    name_result = ESP_FAIL;
    assert(!initialize_mdns() && delegate_adds == prev_delegates);
#if !CONFIG_SUPRAMATIC_MATTER_SETUP
    assert(delegate_adds == 0);
#endif
    std::puts(
        "Native mDNS: standalone product name, shared CHIP hostname before HAP, pre-registered "
        "UI delegate and checked initialization failures passed");
}
