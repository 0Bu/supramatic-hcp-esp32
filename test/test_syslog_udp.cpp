// SPDX-License-Identifier: MIT
// Real loopback datagrams exercise the production BSD/lwIP transport adapter.
#include "syslog_udp.hpp"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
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

    uint32_t direct_ip{};
    assert(supramatic::syslog::parse_ipv4_host("127.0.0.1", direct_ip));
    assert(direct_ip == 0x7F000001U);
    const supramatic::syslog::udp::Endpoint endpoint{direct_ip, ntohs(address.sin_port)};
    const int                               sender = supramatic::syslog::udp::open();
    assert(sender >= 0 && (::fcntl(sender, F_GETFL) & O_NONBLOCK));
    const char* message = "<14>1 - supramatic-hcp-esp32 - - - - loopback test";
    for (unsigned i = 0; i < 2; ++i) {
        assert(supramatic::syslog::udp::send(sender, endpoint, message, std::strlen(message)) ==
               static_cast<int>(std::strlen(message)));
        char data[320]{};
        assert(::recv(receiver, data, sizeof(data), 0) == static_cast<int>(std::strlen(message)));
        assert(std::strcmp(data, message) == 0);
    }

    const auto localhost_res = supramatic::syslog::udp::resolve("localhost", true);
    assert(localhost_res.status == supramatic::syslog::udp::ResolveStatus::Resolved);
    assert(supramatic::syslog::is_usable_ipv4_host(localhost_res.ipv4_host));
    const supramatic::syslog::udp::Endpoint local_endpoint{localhost_res.ipv4_host,
                                                           ntohs(address.sin_port)};
    assert(supramatic::syslog::udp::send(sender, local_endpoint, message, std::strlen(message)) ==
           static_cast<int>(std::strlen(message)));
    {
        char data[320]{};
        assert(::recv(receiver, data, sizeof(data), 0) == static_cast<int>(std::strlen(message)));
        assert(std::strcmp(data, message) == 0);
    }

    const auto missing = supramatic::syslog::udp::resolve("nonexistent.invalid", true);
    assert(missing.status == supramatic::syslog::udp::ResolveStatus::Failed);

    for (const auto bad : {supramatic::syslog::udp::Endpoint{0x00000000U, 514},
                           supramatic::syslog::udp::Endpoint{0xE0000001U, 514},
                           supramatic::syslog::udp::Endpoint{0x7F000001U, 0}}) {
        errno = 0;
        assert(supramatic::syslog::udp::send(sender, bad, message, std::strlen(message)) == -1);
        assert(errno == EINVAL);
    }

    supramatic::syslog::udp::cancel_resolve();
    supramatic::syslog::udp::close(sender);
    ::close(receiver);
    std::puts("Syslog UDP: real loopback delivery, hostname resolution, and invalid endpoint "
              "rejection passed");
}
