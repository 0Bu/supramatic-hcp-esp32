// SPDX-License-Identifier: AGPL-3.0-only
#include "syslog_udp.hpp"
#include <cerrno>
#include <fcntl.h>
#ifdef ESP_PLATFORM
#include "lwip/sockets.h"
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
namespace supramatic::syslog::udp {
int open() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;
    if (::fcntl(fd, F_SETFL, O_NONBLOCK) == -1) {
        const auto error = errno;
        ::close(fd);
        errno = error;
        return -1;
    }
    return fd;
}
int send(int socket, const Config& target, const char* packet, size_t bytes) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port   = htons(target.port);
    if (::inet_pton(AF_INET, target.server, &address.sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }
    return static_cast<int>(::sendto(socket, packet, bytes, MSG_DONTWAIT,
                                     reinterpret_cast<const sockaddr*>(&address), sizeof(address)));
}
void close(int socket) { ::close(socket); }
} // namespace supramatic::syslog::udp
