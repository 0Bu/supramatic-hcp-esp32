// SPDX-License-Identifier: MIT
#pragma once
#include "logic/syslog_policy.hpp"
#include <cstddef>
#include <cstdint>

namespace supramatic::syslog::udp {
struct Endpoint {
    uint32_t ipv4_host{};
    uint16_t port{};
};

enum class ResolveStatus : uint8_t { Pending, Resolved, Failed };

struct ResolveResult {
    ResolveStatus status = ResolveStatus::Failed;
    uint32_t      ipv4_host{};
    int           error{};
};

enum class ProbeStatus : uint8_t { Pending, Reachable, Unreachable };

struct ProbeResult {
    ProbeStatus status = ProbeStatus::Unreachable;
    int         socket = -1;
    int         error{};
};

int           open();
ResolveResult resolve(const char* host, bool start);
void          cancel_resolve();
ProbeResult   start_probe(const Endpoint& target);
ProbeResult   poll_probe(int socket);
void          close_probe(int socket);
VerifyResult  probe_save_target(const Config& config, uint32_t dns_timeout_ms,
                                uint32_t tcp_timeout_ms, bool (*cancel)() = nullptr);
int           send(int socket, const Endpoint& target, const char* packet, size_t bytes);
void          close(int socket);
} // namespace supramatic::syslog::udp
