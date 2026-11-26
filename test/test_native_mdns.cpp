// SPDX-License-Identifier: AGPL-3.0-only
#include <cassert>
#include <cstring>
#include <string>
#include <cstdio>
constexpr int ESP_OK = 0, ESP_FAIL = -1;
unsigned      initializations{}, names{}, mac_reads{};
int           init_result{}, name_result{};
bool          shared_ok = true;
std::string   primary;
int           mdns_init() {
    ++initializations;
    return init_result;
}
int mdns_hostname_set(const char* host) {
    ++names;
    primary = host;
    return name_result;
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
    shared_ok = false;
    assert(!initialize_mdns() && initializations == 1 && names == 1);
    shared_ok = true;
#else
    assert(primary == "supramatic-hcp-esp32" && mac_reads == 0);
#endif
    init_result         = ESP_FAIL;
    const auto previous = names;
    assert(!initialize_mdns() && names == previous);
    init_result = ESP_OK;
    name_result = ESP_FAIL;
    assert(!initialize_mdns());
    std::puts("Native mDNS: standalone product name, shared CHIP hostname before HAP and checked "
              "initialization failures passed");
}
