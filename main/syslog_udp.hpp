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

int           open();
ResolveResult resolve(const char* host, bool start);
void          cancel_resolve();
int           send(int socket, const Endpoint& target, const char* packet, size_t bytes);
void          close(int socket);
} // namespace supramatic::syslog::udp
