// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "wifi_credentials.hpp"
#include "pairing_config.hpp"
#include "http_address.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>

namespace supramatic::setup {
struct Credentials {
    char ssid[33]{};
    char password[65]{};
};
#pragma pack(push, 1)
struct Config {
    uint32_t    magic           = 0x534D4331;
    uint16_t    version         = 1;
    uint16_t    bytes           = sizeof(Config);
    uint32_t    generation      = 1;
    uint8_t     wifi_pending    = 0;
    uint8_t     pairing_pending = 1;
    char        code[9]{};
    char        setup_id[5]{};
    char        reserved[17]{}; // v1 layout: reserved bytes from retired firmware, preserved
    Credentials active{}, candidate{};
    uint32_t    crc{};
};
#pragma pack(pop)
static_assert(std::is_trivially_copyable<Config>::value && sizeof(Config) < 512);
static_assert(sizeof(Config) == 245 && offsetof(Config, active) == 45); // preserve deployed v1
inline uint32_t config_crc(const uint8_t* data, size_t size) noexcept {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit) crc = (crc >> 1U) ^ ((crc & 1U) ? 0xEDB88320U : 0U);
    }
    return ~crc;
}
inline void seal(Config& config) noexcept {
    config.crc = config_crc(reinterpret_cast<const uint8_t*>(&config), offsetof(Config, crc));
}
template <size_t N> inline bool terminated(const char (&text)[N]) noexcept {
    return std::memchr(text, 0, N) != nullptr;
}
inline bool credentials_valid(const Credentials& c, bool allow_empty) noexcept {
    if (!terminated(c.ssid) || !terminated(c.password)) return false;
    if (c.ssid[0] == 0) return allow_empty && c.password[0] == 0;
    return wifi_credentials_error(c.ssid, c.password) == WifiCredentialError::None;
}
inline bool config_valid(const Config& c) noexcept {
    if (c.magic != 0x534D4331 || c.version != 1 || c.bytes != sizeof(Config) ||
        c.wifi_pending > 1 || c.pairing_pending > 1 ||
        c.crc != config_crc(reinterpret_cast<const uint8_t*>(&c), offsetof(Config, crc)))
        return false;
    if (!terminated(c.code) || !terminated(c.setup_id) || !pairing_code_valid(c.code)) return false;
    if (std::strlen(c.setup_id) != 4) return false;
    for (unsigned i = 0; i < 4; ++i)
        if (!((c.setup_id[i] >= 'A' && c.setup_id[i] <= 'Z') ||
              (c.setup_id[i] >= '0' && c.setup_id[i] <= '9')))
            return false;
    if (!credentials_valid(c.active, true) || !credentials_valid(c.candidate, !c.wifi_pending))
        return false;
    return c.generation != 0;
}
// A Host header (or an Origin without its scheme) that names exactly this IP, optionally with the
// default port. Pages answer only their own address, which keeps DNS-rebound names out.
inline bool host_is_ip(std::string_view host, std::string_view ip) noexcept {
    if (ip.empty() || host.size() < ip.size() || host.substr(0, ip.size()) != ip) return false;
    const auto rest = host.substr(ip.size());
    return rest.empty() || rest == ":80";
}
inline bool host_is_lan(std::string_view host, std::string_view ip,
                        std::string_view own_name) noexcept {
    return host_is_ip(host, ip) || host_is_mdns(host, own_name);
}
inline bool offer_setup_code(unsigned paired_controllers, bool pairing_pending) noexcept {
    return paired_controllers == 0 && !pairing_pending;
}
inline bool token_equal(std::string_view expected, std::string_view supplied) noexcept {
    if (expected.size() != 32 || supplied.size() != 32) return false;
    unsigned difference = 0;
    for (size_t i = 0; i < 32; ++i)
        difference |=
            static_cast<unsigned char>(expected[i]) ^ static_cast<unsigned char>(supplied[i]);
    return difference == 0;
}
inline bool new_lease_proven(bool connected, bool expected_ssid, uint32_t association,
                             uint32_t lease, uint32_t association_baseline,
                             uint32_t lease_baseline) noexcept {
    return connected && expected_ssid && association > association_baseline &&
           lease > lease_baseline;
}
} // namespace supramatic::setup
