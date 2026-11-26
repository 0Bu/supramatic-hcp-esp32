#pragma once
// Wi-Fi trial rollback policy with a saturating observation count.
// This is a decision only: network owner's owner performs any checked save/reconnect.
// It never creates a WiFi stack, persists credentials, delays, or reboots.
#include <cstdint>

namespace supramatic::setup {

inline constexpr int     WIFI_BOOT_WINDOW_S    = 30;
inline constexpr int     WIFI_ROLLBACK_GRACE_S = 180;
inline constexpr uint8_t WIFI_AUTH_TO_ROLLBACK = 2;

enum class DiscoClass : uint8_t { None, Auth, ApAbsent, Other };
enum class RollbackAction : uint8_t { Wait, RollBack };

inline constexpr bool wifi_boot_wake_connected(bool got_ip_wake, bool current_lease) noexcept {
    return got_ip_wake && current_lease;
}

// IDF wifi_err_reason_t values remain plain integers for host portability.
// AUTH_EXPIRE (2) is deliberately inconclusive, as it can be ordinary deauth.
inline DiscoClass disco_class(int reason) noexcept {
    switch (reason) {
    case 0:
        return DiscoClass::None;
    case 15:  // 4WAY_HANDSHAKE_TIMEOUT
    case 202: // AUTH_FAIL
    case 204: // HANDSHAKE_TIMEOUT
    case 210: // NO_AP_FOUND_W_COMPATIBLE_SECURITY
    case 211: // NO_AP_FOUND_IN_AUTHMODE
        return DiscoClass::Auth;
    case 201: // NO_AP_FOUND
    case 212: // NO_AP_FOUND_IN_RSSI_THRESHOLD
        return DiscoClass::ApAbsent;
    default:
        return DiscoClass::Other;
    }
}

struct RollbackWatch {
    uint8_t auth = 0;
};

// Call only for a pending credential change without a CURRENT lease, once per
// independent 30-second checkpoint. Repeated loop ticks are not new evidence.
// Clear a previous disconnect reason on reassociation. An absent SSID does not
// implicate the credentials; it gets the full grace window.
inline RollbackAction rollback_step(RollbackWatch& watch, DiscoClass last, int elapsed_s) noexcept {
    if (elapsed_s < WIFI_BOOT_WINDOW_S) return RollbackAction::Wait;
    if (last == DiscoClass::Auth) {
        if (watch.auth < WIFI_AUTH_TO_ROLLBACK) ++watch.auth;
        if (watch.auth >= WIFI_AUTH_TO_ROLLBACK) return RollbackAction::RollBack;
    } else {
        watch.auth = 0;
    }
    return elapsed_s >= WIFI_ROLLBACK_GRACE_S ? RollbackAction::RollBack : RollbackAction::Wait;
}

} // namespace supramatic::setup
