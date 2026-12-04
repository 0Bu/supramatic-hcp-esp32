// SPDX-License-Identifier: MIT
// Severity/RFC 5424 framing adapted from tesla-key-esp32 main/logic/syslog_policy.hpp
// and main/syslog.cpp, commit 8e1273a62cddbcc619082fa6e52bbaa01ca2bfc5 (same author; see
// docs/REUSE.md).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace supramatic::syslog {
struct Config {
    char     server[16]{};
    uint16_t port = 514;
};
inline bool parse_config(std::string_view server, std::string_view port, Config& out) {
    Config staged{};
    if (!port.empty()) {
        if (port.size() > 5) return false;
        unsigned value{};
        for (char c : port) {
            if (c < '0' || c > '9') return false;
            value = value * 10 + static_cast<unsigned>(c - '0');
        }
        if (!value || value > 65535) return false;
        staged.port = static_cast<uint16_t>(value);
    }
    if (!server.empty()) {
        if (server.size() > 15) return false;
        auto remaining = server;
        for (unsigned i = 0; i < 4; ++i) {
            const auto dot = remaining.find('.');
            if ((i < 3) != (dot != std::string_view::npos)) return false;
            const auto part = remaining.substr(0, dot);
            if (part.empty() || part.size() > 3 || (part.size() > 1 && part.front() == '0'))
                return false;
            unsigned value{};
            for (char c : part) {
                if (c < '0' || c > '9') return false;
                value = value * 10 + static_cast<unsigned>(c - '0');
            }
            if (value > 255 || (i == 0 && (value == 0 || value >= 224))) return false;
            if (i < 3) remaining.remove_prefix(dot + 1);
        }
        std::memcpy(staged.server, server.data(), server.size());
    }
    out = staged;
    return true;
}
inline bool valid_config(const Config& config) {
    const auto* end =
        static_cast<const char*>(std::memchr(config.server, 0, sizeof(config.server)));
    if (!end || !config.port) return false;
    Config checked;
    return parse_config(std::string_view(config.server, end - config.server), {}, checked);
}
inline int severity_for_line(std::string_view text) {
    size_t i{};
    if (text.size() >= 2 && text[0] == '\033' && text[1] == '[') {
        i = 2;
        while (i < text.size() && text[i] != 'm') ++i;
        if (i < text.size()) ++i;
    }
    if (i + 2 >= text.size() || text[i + 1] != ' ' || text[i + 2] != '(') return 6;
    switch (text[i]) {
    case 'E':
        return 3;
    case 'W':
        return 4;
    case 'D':
    case 'V':
        return 7;
    default:
        return 6;
    }
}
inline size_t encode(char* out, size_t capacity, std::string_view text) {
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' '))
        text.remove_suffix(1);
    if (text.empty() || text.size() > 255 || !capacity) return 0;
    const int count =
        std::snprintf(out, capacity, "<%d>1 - supramatic-hcp-esp32 - - - - %.*s",
                      8 + severity_for_line(text), static_cast<int>(text.size()), text.data());
    return count > 0 && static_cast<size_t>(count) < capacity ? static_cast<size_t>(count) : 0;
}
} // namespace supramatic::syslog
