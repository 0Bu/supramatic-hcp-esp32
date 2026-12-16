// SPDX-License-Identifier: MIT
#include "syslog_udp.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#ifdef ESP_PLATFORM
#include "lwip/dns.h"
#include "lwip/ip_addr.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include <atomic>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace supramatic::syslog::udp {
namespace {
#ifdef ESP_PLATFORM
// Single-slot lock-free handoff between monitoring io_task and lwIP tcpip_thread.
std::atomic<bool>     req_pending{false};
std::atomic<uint32_t> req_token{0};
char                  req_hostname[SERVER_BUFFER_SIZE]{};
std::atomic<uint64_t> dns_result{0};

// io_task-exclusive state.
uint32_t active_token{0};
uint32_t next_token{0};
bool     start_deferred{false};

uint32_t encode_ip_or_error(const ip_addr_t* ipaddr, int fallback_err) {
    if (ipaddr && IP_IS_V4(ipaddr)) {
        const uint32_t host_ip = ntohl(ip_2_ip4(ipaddr)->addr);
        return is_usable_ipv4_host(host_ip) ? host_ip : (static_cast<uint32_t>(EINVAL) & 0xFFFFU);
    }
    return static_cast<uint32_t>(fallback_err) & 0xFFFFU;
}

void publish_dns_payload(uint32_t token, uint32_t payload) {
    const uint64_t prev       = dns_result.load(std::memory_order_relaxed);
    const uint32_t prev_token = static_cast<uint32_t>(prev >> 32);
    if (prev_token != 0 && static_cast<int32_t>(token - prev_token) <= 0) return;
    dns_result.store((static_cast<uint64_t>(token) << 32) | payload, std::memory_order_release);
}

void dns_found_cb(const char*, const ip_addr_t* ipaddr, void* arg) {
    const uint32_t token = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    publish_dns_payload(token, encode_ip_or_error(ipaddr, EHOSTUNREACH));
}

void dns_start_cb(void*) {
    if (!req_pending.load(std::memory_order_acquire)) return;
    char host[SERVER_BUFFER_SIZE]{};
    std::memcpy(host, req_hostname, sizeof(host));
    host[sizeof(host) - 1] = '\0';
    const uint32_t token   = req_token.load(std::memory_order_relaxed);
    req_pending.store(false, std::memory_order_release);

    ip_addr_t addr{};
#if LWIP_IPV4 && LWIP_IPV6
    const err_t err = dns_gethostbyname_addrtype(
        host, &addr, dns_found_cb, reinterpret_cast<void*>(static_cast<uintptr_t>(token)),
        LWIP_DNS_ADDRTYPE_IPV4);
#else
    const err_t err = dns_gethostbyname(host, &addr, dns_found_cb,
                                        reinterpret_cast<void*>(static_cast<uintptr_t>(token)));
#endif
    if (err == ERR_OK) {
        publish_dns_payload(token, encode_ip_or_error(&addr, EHOSTUNREACH));
    } else if (err != ERR_INPROGRESS) {
        const int posix_err = (err == ERR_MEM) ? ENOMEM : EHOSTUNREACH;
        publish_dns_payload(token, static_cast<uint32_t>(posix_err) & 0xFFFFU);
    }
}

ResolveResult try_start(const char* host, size_t len) {
    if (req_pending.load(std::memory_order_acquire)) {
        start_deferred = true;
        return {ResolveStatus::Pending, 0, 0};
    }
    if (++next_token == 0) next_token = 1;
    active_token = next_token;
    std::memset(req_hostname, 0, sizeof(req_hostname));
    std::memcpy(req_hostname, host, len);
    req_token.store(active_token, std::memory_order_relaxed);
    req_pending.store(true, std::memory_order_release);
    start_deferred = false;
    if (tcpip_try_callback(dns_start_cb, nullptr) != ERR_OK) {
        req_pending.store(false, std::memory_order_release);
        active_token = 0;
        return {ResolveStatus::Failed, 0, ENOMEM};
    }
    return {ResolveStatus::Pending, 0, 0};
}
#endif
} // namespace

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

ResolveResult resolve(const char* host, bool start) {
    if (!host || !host[0]) return {ResolveStatus::Failed, 0, EINVAL};
    const size_t len = std::strlen(host);
    if (len > MAX_SERVER_LENGTH) return {ResolveStatus::Failed, 0, EINVAL};

    uint32_t direct{};
    if (parse_ipv4_host(std::string_view(host, len), direct)) {
        return {ResolveStatus::Resolved, direct, 0};
    }

#ifdef ESP_PLATFORM
    if (start || start_deferred) {
        const ResolveResult started = try_start(host, len);
        if (started.status == ResolveStatus::Failed || start_deferred || !active_token)
            return started;
    }
    if (!active_token) return {ResolveStatus::Failed, 0, EHOSTUNREACH};
    const uint64_t res = dns_result.load(std::memory_order_acquire);
    if (static_cast<uint32_t>(res >> 32) == active_token) {
        active_token           = 0;
        const uint32_t payload = static_cast<uint32_t>(res);
        if (is_usable_ipv4_host(payload)) return {ResolveStatus::Resolved, payload, 0};
        const int err = static_cast<int>(payload & 0xFFFFU);
        return {ResolveStatus::Failed, 0, err ? err : EHOSTUNREACH};
    }
    return {ResolveStatus::Pending, 0, 0};
#else
    (void)start;
    addrinfo hints{};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* list    = nullptr;
    const int gai     = ::getaddrinfo(host, nullptr, &hints, &list);
    if (gai != 0) {
        if (list) ::freeaddrinfo(list);
        return {ResolveStatus::Failed, 0, EHOSTUNREACH};
    }
    bool saw_unusable_ipv4 = false;
    for (const addrinfo* entry = list; entry != nullptr; entry = entry->ai_next) {
        if (entry->ai_family == AF_INET && entry->ai_addr &&
            entry->ai_addrlen >= sizeof(sockaddr_in)) {
            const auto*    sin       = reinterpret_cast<const sockaddr_in*>(entry->ai_addr);
            const uint32_t candidate = ntohl(sin->sin_addr.s_addr);
            if (is_usable_ipv4_host(candidate)) {
                ::freeaddrinfo(list);
                return {ResolveStatus::Resolved, candidate, 0};
            }
            saw_unusable_ipv4 = true;
        }
    }
    if (list) ::freeaddrinfo(list);
    return {ResolveStatus::Failed, 0, saw_unusable_ipv4 ? EINVAL : EHOSTUNREACH};
#endif
}

void cancel_resolve() {
#ifdef ESP_PLATFORM
    active_token   = 0;
    start_deferred = false;
#endif
}

ProbeResult start_probe(const Endpoint& target) {
    if (!syslog_tcp_probe_port_valid(target.port) || !is_usable_ipv4_host(target.ipv4_host)) {
        return {ProbeStatus::Unreachable, -1, EINVAL};
    }

    const int probe_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (probe_fd < 0) {
        return {ProbeStatus::Unreachable, -1, errno};
    }

    if (probe_fd >= FD_SETSIZE) {
        ::close(probe_fd);
        return {ProbeStatus::Unreachable, -1, EMFILE};
    }

    const int flags = ::fcntl(probe_fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(probe_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        const int err = errno ? errno : EIO;
        ::close(probe_fd);
        return {ProbeStatus::Unreachable, -1, err};
    }

    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_port        = htons(target.port);
    address.sin_addr.s_addr = htonl(target.ipv4_host);

    if (::connect(probe_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
        ::close(probe_fd);
        return {ProbeStatus::Reachable, -1, 0};
    }

    const int err = errno;
    if (err == EINPROGRESS || err == EALREADY || err == EWOULDBLOCK) {
        return {ProbeStatus::Pending, probe_fd, 0};
    }

    ::close(probe_fd);
    return {syslog_tcp_probe_connected(err) ? ProbeStatus::Reachable : ProbeStatus::Unreachable, -1,
            syslog_tcp_probe_connected(err) ? 0 : err};
}

ProbeResult poll_probe(int probe_fd) {
    if (probe_fd < 0) {
        return {ProbeStatus::Unreachable, -1, EBADF};
    }
    if (probe_fd >= FD_SETSIZE) {
        ::close(probe_fd);
        return {ProbeStatus::Unreachable, -1, EMFILE};
    }

    fd_set write_fds{};
    fd_set err_fds{};
    FD_ZERO(&write_fds);
    FD_ZERO(&err_fds);
    FD_SET(probe_fd, &write_fds);
    FD_SET(probe_fd, &err_fds);

    timeval   tv{};
    const int ready = ::select(probe_fd + 1, nullptr, &write_fds, &err_fds, &tv);
    if (ready < 0) {
        if (errno == EINTR) {
            return {ProbeStatus::Pending, probe_fd, 0};
        }
        const int err = errno ? errno : EIO;
        ::close(probe_fd);
        return {ProbeStatus::Unreachable, -1, err};
    }
    if (ready == 0) {
        return {ProbeStatus::Pending, probe_fd, 0};
    }

    int       so_err = 0;
    socklen_t len    = sizeof(so_err);
    if (::getsockopt(probe_fd, SOL_SOCKET, SO_ERROR, &so_err, &len) < 0) {
        so_err = errno ? errno : EIO;
    }
    ::close(probe_fd);
    if (syslog_tcp_probe_connected(so_err)) {
        return {ProbeStatus::Reachable, -1, 0};
    }
    return {ProbeStatus::Unreachable, -1, so_err ? so_err : ECONNREFUSED};
}

void close_probe(int probe_fd) {
    if (probe_fd >= 0) {
        ::close(probe_fd);
    }
}

int send(int socket, const Endpoint& target, const char* packet, size_t bytes) {
    if (!target.port || !is_usable_ipv4_host(target.ipv4_host)) {
        errno = EINVAL;
        return -1;
    }
    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_port        = htons(target.port);
    address.sin_addr.s_addr = htonl(target.ipv4_host);
    return static_cast<int>(::sendto(socket, packet, bytes, MSG_DONTWAIT,
                                     reinterpret_cast<const sockaddr*>(&address), sizeof(address)));
}

void close(int socket) { ::close(socket); }
} // namespace supramatic::syslog::udp
