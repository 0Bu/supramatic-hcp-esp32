// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "logic/syslog_policy.hpp"
namespace supramatic::syslog::udp {
int  open();
int  send(int socket, const Config& target, const char* packet, size_t bytes);
void close(int socket);
} // namespace supramatic::syslog::udp
