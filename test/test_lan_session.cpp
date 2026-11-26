// SPDX-License-Identifier: AGPL-3.0-only
// Home-network request gating: Host/Origin binding and the browser-update session check.
#include "logic/lan_session.hpp"

#include <cstdio>
#include <cstring>
#include <string_view>

namespace {
unsigned checks = 0, failures = 0;
} // namespace

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                   \
            ++failures;                                                                            \
        }                                                                                          \
    } while (false)

using namespace supramatic::setup;

namespace {
constexpr char ip[]       = "192.0.2.23";
constexpr char own_name[] = "supramatic-hcp-esp32-ABCDEF123456.local";
constexpr char token[]    = "0123456789abcdef0123456789abcdef";
LanSession     healthy() { return LanSession{true, true, false, false, 1'000}; }

void test_host_binding() {
    // Only the station address or the registered alias is answered.
    CHECK(lan_host_allowed(ip, ip, own_name));
    CHECK(lan_host_allowed("192.0.2.23:80", ip, own_name));
    CHECK(lan_host_allowed(own_name, ip, own_name));
    CHECK(lan_host_allowed("SUPRAMATIC-HCP-ESP32-abcdef123456.LOCAL.:80", ip, own_name));
    for (auto bad :
         {"192.0.2.23:8080", "192.0.2.230", "192.0.2.23.evil.test", "evil.test", "",
          "supramatic-hcp-esp32-000000000000.local", "supramatic-hcp-esp32-ABCDEF123456.local/",
          "user@192.0.2.23", "supramatic-hcp-esp32-ABCDEF123456.local.evil.test"})
        CHECK(!lan_host_allowed(bad, ip, own_name));
    // Without a station address, or with an unregistered alias, nothing is answered.
    CHECK(!lan_host_allowed(ip, "", own_name));
    CHECK(!lan_host_allowed(own_name, ip, ""));
    CHECK(!lan_host_allowed(own_name, ip, "evil.local"));
}

void test_origin_binding() {
    // No Origin header: a plain same-origin fetch or a non-browser client.
    CHECK(lan_origin_allowed(false, "", ip, own_name));
    CHECK(lan_origin_allowed(false, "http://evil.test", ip, own_name));
    // A browser Origin must be plain HTTP and name this device.
    CHECK(lan_origin_allowed(true, "http://192.0.2.23", ip, own_name));
    CHECK(lan_origin_allowed(true, "http://192.0.2.23:80", ip, own_name));
    CHECK(lan_origin_allowed(true, "http://supramatic-hcp-esp32-ABCDEF123456.local", ip, own_name));
    for (auto bad : {"https://192.0.2.23", "http://192.0.2.24", "http://evil.test",
                     "http://192.0.2.23:8080", "http://", "192.0.2.23", "http://192.0.2.23/path"})
        CHECK(!lan_origin_allowed(true, bad, ip, own_name));
}

void test_ota_session() {
    const auto session = healthy();
    CHECK(ota_session_allowed(session, 1'000, token, token));
    CHECK(ota_session_allowed(session, 1'500, token, token)); // oldest usable snapshot
    CHECK(!ota_session_allowed(session, 1'501, token, token));
    CHECK(!ota_session_allowed(session, 999, token, token)); // owner clock moved backwards
    // A stale, faulted, pending or offline device never opens the inactive slot.
    for (unsigned flag = 0; flag < 4; ++flag) {
        LanSession blocked = session;
        if (flag == 0) blocked.connected = false;
        if (flag == 1) blocked.hap_ready = false;
        if (flag == 2) blocked.fault = true;
        if (flag == 3) blocked.pending = true;
        CHECK(!ota_session_allowed(blocked, 1'000, token, token));
    }
    // The token is compared in full and must be the 32-character LAN session token.
    char wrong[sizeof(token)];
    std::memcpy(wrong, token, sizeof(wrong));
    wrong[sizeof(wrong) - 2] ^= 1;
    CHECK(!ota_session_allowed(session, 1'000, token, wrong));
    CHECK(!ota_session_allowed(session, 1'000, token, ""));
    CHECK(!ota_session_allowed(session, 1'000, token, std::string_view(token, 31)));
    CHECK(!ota_session_allowed(session, 1'000, "", token));
    CHECK(!ota_session_allowed(session, 1'000, token, std::string_view(token, 33)));
}
} // namespace

int main() {
    test_host_binding();
    test_origin_binding();
    test_ota_session();
    std::printf("lan session: %u checks, %u failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
