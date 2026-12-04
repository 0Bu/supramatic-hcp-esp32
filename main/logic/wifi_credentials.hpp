#pragma once
// Adapted from tesla-key-esp32/main/logic/wifi_credentials.hpp
// commit 930b6967b296dab8a08c72890eb4e9662344621a (same author; see docs/REUSE.md).
// Namespace and noexcept adapted; byte-preserving credential rules are retained.
#include <string_view>

namespace supramatic::setup {

enum class WifiCredentialError {
    None,
    SsidLength,
    EmbeddedNul,
    PasswordLength,
    RawPskNotHex,
};

inline bool wifi_is_hex_psk(std::string_view password) noexcept {
    if (password.size() != 64) return false;
    for (const unsigned char character : password) {
        const bool hex = (character >= '0' && character <= '9') ||
                         (character >= 'a' && character <= 'f') ||
                         (character >= 'A' && character <= 'F');
        if (!hex) return false;
    }
    return true;
}

// SSIDs and passwords are byte strings. Do not trim, truncate, or normalize.
// An explicitly empty password means an open network; absence is an HTTP error
// for the caller to reject before this function. NUL would truncate C-string APIs.
inline WifiCredentialError wifi_credentials_error(std::string_view ssid,
                                                  std::string_view password) noexcept {
    if (ssid.empty() || ssid.size() > 32) return WifiCredentialError::SsidLength;
    if (ssid.find('\0') != std::string_view::npos || password.find('\0') != std::string_view::npos)
        return WifiCredentialError::EmbeddedNul;
    if (password.empty()) return WifiCredentialError::None;
    if (password.size() == 64)
        return wifi_is_hex_psk(password) ? WifiCredentialError::None
                                         : WifiCredentialError::RawPskNotHex;
    if (password.size() < 8 || password.size() > 63) return WifiCredentialError::PasswordLength;
    return WifiCredentialError::None;
}

inline const char* wifi_credentials_reason(WifiCredentialError error) noexcept {
    switch (error) {
    case WifiCredentialError::None:
        return "";
    case WifiCredentialError::SsidLength:
        return "SSID must be 1-32 bytes";
    case WifiCredentialError::EmbeddedNul:
        return "SSID/password contains an invalid NUL byte";
    case WifiCredentialError::PasswordLength:
        return "password must be empty, 8-63 bytes, or a 64-hex PSK";
    case WifiCredentialError::RawPskNotHex:
        return "a 64-byte WiFi PSK must contain hexadecimal digits only";
    }
    return "invalid WiFi credentials";
}

} // namespace supramatic::setup
