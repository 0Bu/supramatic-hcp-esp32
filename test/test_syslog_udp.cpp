// SPDX-License-Identifier: AGPL-3.0-only
// Real loopback datagrams exercise the production BSD/lwIP transport adapter.
#include "syslog_udp.hpp"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#include <cassert>
#include <cstring>
#include <cstdio>
int main() {
    const int receiver = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(receiver >= 0);
    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(::bind(receiver, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    socklen_t bytes = sizeof(address);
    assert(getsockname(receiver, reinterpret_cast<sockaddr*>(&address), &bytes) == 0);
    timeval timeout{1, 0};
    assert(setsockopt(receiver, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    supramatic::syslog::Config config;
    std::strcpy(config.server, "127.0.0.1");
    config.port      = ntohs(address.sin_port);
    const int sender = supramatic::syslog::udp::open();
    assert(sender >= 0 && (::fcntl(sender, F_GETFL) & O_NONBLOCK));
    const char* message = "<14>1 - supramatic-hcp-esp32 - - - - loopback test";
    for (unsigned i = 0; i < 2; ++i) {
        assert(supramatic::syslog::udp::send(sender, config, message, std::strlen(message)) ==
               static_cast<int>(std::strlen(message)));
        char data[320]{};
        assert(::recv(receiver, data, sizeof(data), 0) == static_cast<int>(std::strlen(message)));
        assert(std::strcmp(data, message) == 0);
    }
    supramatic::syslog::udp::close(sender);
    ::close(receiver);
    std::puts("Syslog UDP: real loopback delivery through the production nonblocking reused socket "
              "passed");
}
