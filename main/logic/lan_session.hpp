// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Home-network request gating. The LAN session token guards request intent (cross-origin and
// blind-submission safety), not an individual user identity; the product decision and its
// consequences are documented in docs/PROVISIONING.md. Browser updates additionally require a
// live, healthy session snapshot, so a stale or faulted device never opens an inactive slot.
#include "setup_config.hpp"
#include <cstdint>
#include <string_view>

namespace supramatic::setup {
// Answer only requests that name this device's station address or its registered mDNS alias.
inline bool lan_host_allowed(std::string_view host, std::string_view ip,
                             std::string_view own_name) noexcept {
    return !ip.empty() && host_is_lan(host, ip, own_name);
}
// The Origin header is optional. When a browser sends it, it must be a plain-HTTP origin for
// this device; a foreign or non-HTTP origin is a cross-origin request.
inline bool lan_origin_allowed(bool present, std::string_view origin, std::string_view ip,
                               std::string_view own_name) noexcept {
    if (!present) return true;
    constexpr std::string_view scheme = "http://";
    if (origin.size() <= scheme.size() || origin.substr(0, scheme.size()) != scheme) return false;
    return lan_host_allowed(origin.substr(scheme.size()), ip, own_name);
}
// The owner publishes this snapshot; the age limit rejects a request answered from stale state.
struct LanSession {
    bool     connected{};
    bool     hap_ready{};
    bool     fault{};
    bool     pending{};
    uint64_t uptime_ms{};
};
inline constexpr uint64_t lan_session_max_age_ms = 500;
inline bool               ota_session_allowed(const LanSession& session, uint64_t now_ms,
                                              std::string_view expected_token,
                                              std::string_view supplied_token) noexcept {
    if (!session.connected || !session.hap_ready || session.fault || session.pending) return false;
    if (now_ms < session.uptime_ms || now_ms - session.uptime_ms > lan_session_max_age_ms)
        return false;
    return token_equal(expected_token, supplied_token);
}
} // namespace supramatic::setup
