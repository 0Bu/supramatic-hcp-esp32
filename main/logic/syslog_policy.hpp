// SPDX-License-Identifier: MIT
// Severity/RFC 5424 framing adapted from tesla-key-esp32 main/logic/syslog_policy.hpp
// and main/syslog.cpp, commit 8e1273a62cddbcc619082fa6e52bbaa01ca2bfc5 (same author; see
// docs/REUSE.md).
#pragma once
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <type_traits>

namespace supramatic::syslog {
inline constexpr size_t MAX_SERVER_LENGTH  = 127;
inline constexpr size_t SERVER_BUFFER_SIZE = MAX_SERVER_LENGTH + 1;

inline constexpr uint64_t kSyslogTcpProbeTimeoutMs = 800;
inline constexpr uint64_t kSyslogTcpProbeHoldMs    = 60000;
inline constexpr uint64_t kSyslogTcpProbeRetryMs   = 10000;
inline constexpr uint64_t kSyslogSaveDnsTimeoutMs  = 2000;

enum class ProbeReason : uint8_t {
    None,
    Pending,
    Ok,
    NoWifi,
    Dns,
    Refused,
    Timeout,
    Unreachable,
};

struct VerifyResult {
    ProbeReason reason = ProbeReason::Unreachable;
    int         error{};
    bool        cancelled{};
};

constexpr bool syslog_tcp_probe_port_valid(uint16_t port) noexcept { return port != 0; }

constexpr bool syslog_tcp_probe_connected(int err) noexcept { return err == 0 || err == EISCONN; }

constexpr bool syslog_tcp_probe_hold_active(bool hold_active, uint64_t checked_at,
                                            uint64_t now_ms) noexcept {
    return hold_active && now_ms >= checked_at && (now_ms - checked_at) < kSyslogTcpProbeHoldMs;
}

constexpr ProbeReason syslog_probe_reason_from_errno(int err) noexcept {
    if (syslog_tcp_probe_connected(err)) return ProbeReason::Ok;
    if (err == ECONNREFUSED) return ProbeReason::Refused;
    if (err == ETIMEDOUT) return ProbeReason::Timeout;
    return ProbeReason::Unreachable;
}

constexpr const char* syslog_probe_reason_name(ProbeReason reason) noexcept {
    switch (reason) {
    case ProbeReason::None:
        return "none";
    case ProbeReason::Pending:
        return "pending";
    case ProbeReason::Ok:
        return "ok";
    case ProbeReason::NoWifi:
        return "no_wifi";
    case ProbeReason::Dns:
        return "dns";
    case ProbeReason::Refused:
        return "refused";
    case ProbeReason::Timeout:
        return "timeout";
    case ProbeReason::Unreachable:
        return "unreachable";
    }
    return "unreachable";
}

constexpr const char* syslog_save_probe_http_message(ProbeReason reason) noexcept {
    switch (reason) {
    case ProbeReason::None:
    case ProbeReason::Ok:
        return "Syslog settings saved";
    case ProbeReason::NoWifi:
        return "Wi-Fi is not connected";
    case ProbeReason::Dns:
        return "Syslog DNS lookup failed";
    case ProbeReason::Refused:
        return "Syslog connection refused";
    case ProbeReason::Pending:
    case ProbeReason::Timeout:
        return "Syslog connection timed out";
    case ProbeReason::Unreachable:
        return "Syslog target unreachable";
    }
    return "Syslog target unreachable";
}

constexpr int syslog_save_probe_http_status(ProbeReason reason) noexcept {
    switch (reason) {
    case ProbeReason::None:
    case ProbeReason::Ok:
        return 200;
    case ProbeReason::NoWifi:
        return 503;
    case ProbeReason::Pending:
    case ProbeReason::Timeout:
        return 504;
    case ProbeReason::Dns:
    case ProbeReason::Refused:
    case ProbeReason::Unreachable:
        return 502;
    }
    return 502;
}

struct Config {
    char     server[SERVER_BUFFER_SIZE]{};
    uint16_t port = 514;
};
static_assert(std::is_trivially_copyable<Config>::value, "syslog config must own no heap storage");

inline constexpr bool is_usable_ipv4_host(uint32_t ipv4_host) noexcept {
    const uint32_t first = (ipv4_host >> 24) & 0xFFU;
    return first != 0 && first < 224;
}

inline bool parse_ipv4_host(std::string_view server, uint32_t& ipv4_host) noexcept {
    if (server.empty() || server.size() > 15) return false;
    auto     remaining = server;
    uint32_t addr{};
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
        if (value > 255) return false;
        addr = (addr << 8) | value;
        if (i < 3) remaining.remove_prefix(dot + 1);
    }
    if (!is_usable_ipv4_host(addr)) return false;
    ipv4_host = addr;
    return true;
}

inline bool is_ipv4_address(std::string_view server) noexcept {
    uint32_t unused{};
    return parse_ipv4_host(server, unused);
}

inline bool parse_hostname(std::string_view server, char (&out)[SERVER_BUFFER_SIZE]) noexcept {
    if (server.empty() || server.size() > MAX_SERVER_LENGTH) return false;
    char   staged[SERVER_BUFFER_SIZE]{};
    size_t pos{};
    bool   last_label_all_digits = false;
    auto   remaining             = server;
    for (;;) {
        const auto dot   = remaining.find('.');
        const auto label = dot == std::string_view::npos ? remaining : remaining.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-')
            return false;
        bool all_digits = true;
        for (char c : label) {
            const bool is_digit = c >= '0' && c <= '9';
            const bool is_upper = c >= 'A' && c <= 'Z';
            const bool is_lower = c >= 'a' && c <= 'z';
            if (!is_digit) all_digits = false;
            if (!is_digit && !is_upper && !is_lower && c != '-') return false;
            staged[pos++] = is_upper ? static_cast<char>(c + ('a' - 'A')) : c;
        }
        last_label_all_digits = all_digits;
        if (dot == std::string_view::npos) break;
        staged[pos++] = '.';
        remaining.remove_prefix(dot + 1);
        if (remaining.empty()) return false;
    }
    if (last_label_all_digits) return false;
    std::memcpy(out, staged, sizeof(staged));
    return true;
}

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
        uint32_t ipv4_host{};
        if (parse_ipv4_host(server, ipv4_host)) {
            std::memcpy(staged.server, server.data(), server.size());
        } else if (!parse_hostname(server, staged.server)) {
            return false;
        }
    }
    out = staged;
    return true;
}
inline bool valid_config(const Config& config) {
    const auto* end =
        static_cast<const char*>(std::memchr(config.server, 0, sizeof(config.server)));
    if (!end || !config.port) return false;
    Config checked{};
    if (!parse_config(std::string_view(config.server, static_cast<size_t>(end - config.server)), {},
                      checked))
        return false;
    return std::memcmp(checked.server, config.server, sizeof(config.server)) == 0;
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
