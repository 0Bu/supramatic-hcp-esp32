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
#include <string>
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

    // Non-blocking TCP reachability probe: listening loopback socket vs closed port vs bad target.
    {
        const int listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        assert(listener >= 0);
        sockaddr_in listen_addr{};
        listen_addr.sin_family      = AF_INET;
        listen_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(::bind(listener, reinterpret_cast<sockaddr*>(&listen_addr), sizeof(listen_addr)) ==
               0);
        assert(::listen(listener, 16) == 0);
        socklen_t listen_len = sizeof(listen_addr);
        assert(getsockname(listener, reinterpret_cast<sockaddr*>(&listen_addr), &listen_len) == 0);
        const uint16_t listen_port = ntohs(listen_addr.sin_port);

        auto probe = supramatic::syslog::udp::start_probe({INADDR_LOOPBACK, listen_port});
        for (unsigned spin = 0;
             spin < 50 && probe.status == supramatic::syslog::udp::ProbeStatus::Pending; ++spin) {
            usleep(1000);
            probe = supramatic::syslog::udp::poll_probe(probe.socket);
        }
        assert(probe.status == supramatic::syslog::udp::ProbeStatus::Reachable);
        assert(probe.socket < 0 && probe.error == 0);

        // Blocking bounded save-time preflight verifies IPv4 and domain targets against live
        // socket.
        supramatic::syslog::Config save_cfg{};
        assert(
            supramatic::syslog::parse_config("127.0.0.1", std::to_string(listen_port), save_cfg));
        const auto save_ok =
            supramatic::syslog::udp::probe_save_target(save_cfg, 2000, 800, [] { return false; });
        assert(save_ok.reason == supramatic::syslog::ProbeReason::Ok && !save_ok.cancelled &&
               save_ok.error == 0);

        supramatic::syslog::Config host_save_cfg{};
        assert(supramatic::syslog::parse_config("localhost", std::to_string(listen_port),
                                                host_save_cfg));
        const auto host_ok =
            supramatic::syslog::udp::probe_save_target(host_save_cfg, 2000, 800, nullptr);
        assert(host_ok.reason == supramatic::syslog::ProbeReason::Ok && !host_ok.cancelled);

        const auto canceled =
            supramatic::syslog::udp::probe_save_target(save_cfg, 2000, 800, [] { return true; });
        assert(canceled.cancelled && canceled.reason == supramatic::syslog::ProbeReason::Pending);
        ::close(listener);

        // Now listener is closed, so probe must report Unreachable / Refused without blocking.
        probe = supramatic::syslog::udp::start_probe({INADDR_LOOPBACK, listen_port});
        for (unsigned spin = 0;
             spin < 50 && probe.status == supramatic::syslog::udp::ProbeStatus::Pending; ++spin) {
            usleep(1000);
            probe = supramatic::syslog::udp::poll_probe(probe.socket);
        }
        assert(probe.status == supramatic::syslog::udp::ProbeStatus::Unreachable);
        assert(probe.socket < 0 && probe.error != 0);

        const auto save_refused =
            supramatic::syslog::udp::probe_save_target(save_cfg, 2000, 800, nullptr);
        assert(save_refused.reason == supramatic::syslog::ProbeReason::Refused &&
               !save_refused.cancelled);

        supramatic::syslog::Config dns_fail_cfg{};
        assert(supramatic::syslog::parse_config("nonexistent.invalid", "514", dns_fail_cfg));
        const auto save_dns =
            supramatic::syslog::udp::probe_save_target(dns_fail_cfg, 2000, 800, nullptr);
        assert(save_dns.reason == supramatic::syslog::ProbeReason::Dns && !save_dns.cancelled);

        supramatic::syslog::Config empty_cfg{};
        const auto                 save_empty =
            supramatic::syslog::udp::probe_save_target(empty_cfg, 2000, 800, nullptr);
        assert(save_empty.reason == supramatic::syslog::ProbeReason::None && !save_empty.cancelled);

        supramatic::syslog::Config invalid_port_cfg{};
        std::memcpy(invalid_port_cfg.server, "127.0.0.1", sizeof("127.0.0.1"));
        invalid_port_cfg.port = 0;
        const auto save_bad =
            supramatic::syslog::udp::probe_save_target(invalid_port_cfg, 2000, 800, nullptr);
        assert(save_bad.reason == supramatic::syslog::ProbeReason::Unreachable &&
               save_bad.error == EINVAL);

        for (const auto bad : {supramatic::syslog::udp::Endpoint{0x00000000U, 514},
                               supramatic::syslog::udp::Endpoint{0xE0000001U, 514},
                               supramatic::syslog::udp::Endpoint{INADDR_LOOPBACK, 0}}) {
            const auto bad_res = supramatic::syslog::udp::start_probe(bad);
            assert(bad_res.status == supramatic::syslog::udp::ProbeStatus::Unreachable);
            assert(bad_res.socket < 0 && bad_res.error == EINVAL);
        }
    }

    std::puts(
        "Syslog UDP: real loopback delivery, TCP reachability probe, hostname resolution, and "
        "invalid endpoint rejection passed");
}
