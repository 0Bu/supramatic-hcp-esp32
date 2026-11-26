// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <string_view>

namespace supramatic::setup {
inline constexpr char DEVICE_MDNS_LABEL[] = "supramatic-hcp-esp32";
inline constexpr char DEVICE_MDNS_NAME[]  = "supramatic-hcp-esp32.local";
inline constexpr char DEVICE_UI_URL[]     = "http://supramatic-hcp-esp32.local/";
inline char           dns_lower(char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A')) : value;
}
inline bool dns_equal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (dns_lower(a[i]) != dns_lower(b[i])) return false;
    return true;
}
inline bool device_mdns_name(std::string_view name) noexcept {
    if (dns_equal(name, DEVICE_MDNS_NAME)) return true;
    constexpr std::string_view prefix = "supramatic-hcp-esp32-", suffix = ".local";
    if (name.size() <= prefix.size() + suffix.size() || name.size() > 69 ||
        !dns_equal(name.substr(0, prefix.size()), prefix) ||
        !dns_equal(name.substr(name.size() - suffix.size()), suffix))
        return false;
    const auto label = name.substr(0, name.size() - suffix.size());
    if (label.size() > 63 || label.back() == '-') return false;
    for (char c : label) {
        c = dns_lower(c);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    }
    return true;
}
// Whitelist only the actual responder name supplied by the owner, never an arbitrary .local name.
inline bool host_is_mdns(std::string_view host, std::string_view own_name) noexcept {
    if (!device_mdns_name(own_name)) return false;
    if (host.size() >= 3 && host.substr(host.size() - 3) == ":80") host.remove_suffix(3);
    if (!host.empty() && host.back() == '.') host.remove_suffix(1);
    return dns_equal(host, own_name);
}
} // namespace supramatic::setup
