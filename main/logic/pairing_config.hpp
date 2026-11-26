#pragma once
// HAP setup-code banlist adapted from HomeSpan/src/Network.cpp::allowedCode
// (MIT, Copyright (c) 2020-2025 Gregg E. Berman), commit
// 107ffc07f4455754ea89068d8cf2e992de3583e6. Strict length/digit validation is new.
#include <string_view>

namespace supramatic::setup {

inline bool pairing_code_valid(std::string_view code) noexcept {
    if (code.size() != 8) return false;
    bool all_same = true;
    for (const char digit : code) {
        if (digit < '0' || digit > '9') return false;
        if (digit != code.front()) all_same = false;
    }
    return !all_same && code != "12345678" && code != "87654321";
}

} // namespace supramatic::setup
