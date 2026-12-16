// SPDX-License-Identifier: MIT
// Compile the production cursor/transport policy against deterministic I/O failures.
#include "syslog.hpp"
#include "syslog_store.hpp"
#include "syslog_udp.hpp"
#include "logic/diagnostic_log.hpp"
#include "logic/garage_state.hpp"
#include <cassert>
#include <cerrno>
#include <cstring>
#include <string>
#include <vector>
using namespace supramatic;
namespace {
unsigned                   opens{}, closes{}, sends{}, saves{}, resolves{}, cancel_resolves{};
unsigned                   probe_starts{}, probe_polls{}, probe_closes{};
int                        open_mock_probe_fd = -1;
bool                       open_failure{}, send_failure{}, storage_failure{};
syslog::Config             saved;
std::vector<std::string>   packets;
std::vector<uint32_t>      sent_ips;
std::vector<uint32_t>      probed_ips;
syslog::udp::ResolveResult next_resolve_result{syslog::udp::ResolveStatus::Resolved, 0xC0000208U,
                                               0};
syslog::udp::ProbeResult   next_start_probe_result{syslog::udp::ProbeStatus::Reachable, -1, 0};
syslog::udp::ProbeResult   next_poll_probe_result{syslog::udp::ProbeStatus::Reachable, -1, 0};
syslog::VerifyResult       next_save_probe_result{syslog::ProbeReason::Ok, 0, false};
unsigned                   save_probe_calls{};
} // namespace
esp_err_t syslog::load_config(Config& config) {
    config = saved;
    return storage_failure ? ESP_FAIL : ESP_OK;
}
esp_err_t syslog::save_config(const Config& config) {
    ++saves;
    if (storage_failure) return ESP_FAIL;
    saved = config;
    return ESP_OK;
}
int syslog::udp::open() {
    ++opens;
    errno = ENOMEM;
    return open_failure ? -1 : 7;
}
void syslog::udp::close(int fd) {
    assert(fd == 7);
    ++closes;
}
syslog::udp::ResolveResult syslog::udp::resolve(const char* host, bool start) {
    assert(host && host[0]);
    if (start) ++resolves;
    return next_resolve_result;
}
void                     syslog::udp::cancel_resolve() { ++cancel_resolves; }
syslog::udp::ProbeResult syslog::udp::start_probe(const Endpoint& target) {
    assert(is_usable_ipv4_host(target.ipv4_host) && target.port);
    assert(open_mock_probe_fd < 0);
    ++probe_starts;
    probed_ips.push_back(target.ipv4_host);
    if (next_start_probe_result.status == ProbeStatus::Pending) {
        open_mock_probe_fd = 20;
        return {ProbeStatus::Pending, open_mock_probe_fd, 0};
    }
    return next_start_probe_result;
}
syslog::udp::ProbeResult syslog::udp::poll_probe(int fd) {
    assert(fd == open_mock_probe_fd && open_mock_probe_fd >= 0);
    ++probe_polls;
    if (next_poll_probe_result.status != ProbeStatus::Pending) {
        open_mock_probe_fd = -1;
        return {next_poll_probe_result.status, -1, next_poll_probe_result.error};
    }
    return {ProbeStatus::Pending, fd, 0};
}
void syslog::udp::close_probe(int fd) {
    assert(fd == open_mock_probe_fd && open_mock_probe_fd >= 0);
    open_mock_probe_fd = -1;
    ++probe_closes;
}
syslog::VerifyResult syslog::udp::probe_save_target(const Config&, uint32_t dns_ms, uint32_t tcp_ms,
                                                    bool (*cancel)()) {
    assert(dns_ms == kSyslogSaveDnsTimeoutMs && tcp_ms == kSyslogTcpProbeTimeoutMs);
    ++save_probe_calls;
    if (cancel && cancel()) return {ProbeReason::Pending, ECANCELED, true};
    return next_save_probe_result;
}
int syslog::udp::send(int fd, const Endpoint& target, const char* data, size_t bytes) {
    assert(fd == 7 && is_usable_ipv4_host(target.ipv4_host) && target.port);
    ++sends;
    if (send_failure) {
        errno = ENOBUFS;
        return -1;
    }
    sent_ips.push_back(target.ipv4_host);
    packets.emplace_back(data, bytes);
    return static_cast<int>(bytes);
}
syslog::Snapshot snapshot() {
    syslog::Snapshot s;
    assert(syslog::snapshot(s));
    return s;
}
int main() {
    assert(!syslog::configuration_loaded() && !syslog::configured());
    syslog::Config target;
    assert(syslog::parse_config("192.0.2.8", "1514", target));
    for (auto ip : {"192.0.2", "192.0.2.1.1", "01.2.3.4", "256.1.1.1", "0.0.0.0", "224.0.0.1",
                    "http://a", "192.0.2.1\n", "1..2.3", "-bad.example.com", "bad-.example.com",
                    "bad..example.com", ".example.com", "example.com.", "bad_host.example.com",
                    "bad host.example.com", "12345"}) {
        auto before = target;
        assert(!syslog::parse_config(ip, "514", target));
        assert(std::memcmp(&before, &target, sizeof(target)) == 0);
    }
    {
        syslog::Config domain;
        assert(syslog::parse_config("Syslog-1.Sub.Example.DEV", "1514", domain));
        assert(std::string(domain.server) == "syslog-1.sub.example.dev" && domain.port == 1514);
        assert(syslog::valid_config(domain));
        domain.server[0] = 'S';
        assert(!syslog::valid_config(domain));
        domain.server[0]                         = 's';
        domain.server[sizeof(domain.server) - 2] = 'x';
        assert(!syslog::valid_config(domain));

        assert(syslog::parse_config("123.example.com", "", domain));
        assert(std::string(domain.server) == "123.example.com" && domain.port == 514);
        assert(syslog::parse_config("localhost", "", domain));
        assert(std::string(domain.server) == "localhost");
        assert(syslog::parse_config("a.b", "", domain));
        assert(std::string(domain.server) == "a.b");

        const std::string max_domain = std::string(63, 'a') + "." + std::string(63, 'b');
        assert(max_domain.size() == syslog::MAX_SERVER_LENGTH);
        assert(syslog::parse_config(max_domain, "514", domain));
        assert(syslog::valid_config(domain));
        assert(!syslog::parse_config(std::string(64, 'a') + ".com", "514", domain));
        assert(!syslog::parse_config(max_domain + "c", "514", domain));
    }
    for (auto port : {"0", "65536", "-1", "514x", "123456"})
        assert(!syslog::parse_config("192.0.2.8", port, target));
    assert(syslog::severity_for_line("E (42) homekit: fail") == 3);
    assert(syslog::severity_for_line("\033[0;33mW (42) setup: warning") == 4);
    assert(syslog::severity_for_line("V (42) setup: debug") == 7);
    assert(syslog::severity_for_line("Error without SDK prefix") == 6);
    assert(syslog::severity_for_line("\033[unfinished") == 6);
    char packet[320]{};
    assert(syslog::encode(packet, sizeof(packet), std::string(255, 'x')) > 255);
    assert(!syslog::encode(packet, 4, "hello"));
    assert(!syslog::encode(packet, sizeof(packet), " \r\n"));
    storage_failure = true;
    syslog::initialize();
    syslog::poll(true, 0);
    assert(!syslog::configured());
    assert(syslog::configuration_loaded());
    assert(snapshot().storage_error && opens == 0 &&
           snapshot().state == std::string("config_error"));
    storage_failure = false;
    syslog::initialize();
    syslog::poll(true, 0);
    assert(opens == 0 && snapshot().state == std::string("disabled") && saves == 0);
    assert(syslog::configure(target) && saves == 1);
    assert(syslog::configured());
    assert(syslog::configure(target) && saves == 1); // no extra NVS wear
    assert(snapshot().state == std::string("waiting_wifi"));
    syslog::poll(true, 0);
    assert(snapshot().state == std::string("ready") && opens == 0);
    diagnostics::ram_log.append("I (1) startup: boot", 1);
    syslog::poll(false, 1);
    assert(syslog::configured()); // Capture follows configuration, not UDP availability.
    assert(opens == 0 && snapshot().state == std::string("waiting_wifi"));
    syslog::poll(true, 100);
    assert(opens == 1 && sends == 1 &&
           packets.back() == "<14>1 - supramatic-hcp-esp32 - - - - I (1) startup: boot");
    diagnostics::ram_log.append("E (2) homekit: failure\n", 2);
    syslog::poll(true, 101);
    assert(sends == 1); // bounded burst rate
    syslog::poll(true, 200);
    assert(opens == 1 && sends == 2 && packets.back().find("<11>1 ") == 0);
    diagnostics::ram_log.append("password=secret-value", 3);
    syslog::poll(true, 300);
    assert(packets.back().find("[redacted]") != std::string::npos);
    assert(packets.back().find("secret-value") == std::string::npos);
    for (unsigned i = 0; i < 40; ++i) diagnostics::ram_log.append("bounded burst", i);
    syslog::poll(true, 400);
    assert(snapshot().dropped == 8 && snapshot().sent == 4);
    send_failure = true;
    syslog::poll(true, 500);
    assert(snapshot().dropped == 9 && snapshot().error == ENOBUFS && closes == 1);
    const auto calls = sends;
    for (unsigned i = 0; i < 100; ++i) syslog::poll(true, 501 + i);
    assert(sends == calls && opens == 1); // no per-line failure/reconnect storm
    open_failure = true;
    syslog::poll(true, 5500);
    assert(opens == 2 && snapshot().error == ENOMEM && snapshot().dropped == 10);
    send_failure = open_failure = false;
    syslog::poll(true, 10500);
    assert(opens == 3 && snapshot().error == 0 && snapshot().sent == 5);
    syslog::poll(false, 10501);
    syslog::poll(false, 10502);
    assert(closes == 2);
    storage_failure = true;
    auto next       = target;
    next.port       = 5514;
    assert(!syslog::configure(next));
    assert(!syslog::configured());
    assert(snapshot().config.port == 1514 && snapshot().storage_error);
    storage_failure = false;
    assert(syslog::configure(next) && !snapshot().storage_error);
    assert(syslog::configured());
    assert(syslog::parse_config("", "", next) && syslog::configure(next));
    assert(!syslog::configured());
    const auto previous = sends;
    syslog::poll(true, 20000);
    assert(sends == previous && snapshot().state == std::string("disabled"));
    assert(syslog::configure(target));
    for (unsigned i = 0; i < 40; ++i) syslog::poll(true, 40000 + i * 100);
    const auto drained = sends;
    syslog::poll(false, 45000);
    syslog::poll(true, 45001);
    assert(snapshot().state == std::string("ready") && sends == drained);
    syslog::Config disabled;
    assert(syslog::parse_config("", "", disabled) && syslog::configure(disabled));
    diagnostics::LogWindow before, after;
    assert(snapshot().state == std::string("disabled"));
    assert(diagnostics::ram_log.window(before));
    GarageObservation observation{};
    observation.transport.ulp.cookie       = 7;
    observation.transport.ulp.entries      = 1;
    observation.transport.first_error_size = 20;
    observation.counters.crc_errors        = 1;
    uint8_t elf[32]{};
    syslog::trace_hcp(observation, 50000, "test", elf);
    assert(diagnostics::ram_log.window(after) && after.last == before.last);
    assert(syslog::configure(target) && syslog::configured());
    syslog::trace_hcp(observation, 51000, "test", elf);
    assert(diagnostics::ram_log.window(after) && after.last > before.last);
    const auto diagnostic_start = packets.size();
    for (unsigned i = 0; i < 40; ++i) syslog::poll(true, 52000 + i * 100);
    unsigned raw_lines = 0, crc_lines = 0, health_lines = 0, stamped_lines = 0;
    for (size_t i = diagnostic_start; i < packets.size(); ++i) {
        raw_lines += packets[i].find("HCP_RX_ERROR") != std::string::npos;
        stamped_lines += packets[i].find("obs_ms=51000 HCP_RX_ERROR") != std::string::npos;
        crc_lines += packets[i].find("HCP_RX_CRC") != std::string::npos;
        health_lines += packets[i].find("SYSLOG_DIAG") != std::string::npos;
    }
    assert(raw_lines == 1 && crc_lines == 1 && health_lines == 1 && stamped_lines == 1);
    assert(syslog::configure(disabled) && !syslog::configured());
    assert(diagnostics::ram_log.window(before));
    ++observation.counters.crc_errors;
    syslog::trace_hcp(observation, 60000, "test", elf);
    assert(diagnostics::ram_log.window(after) && after.last == before.last);
    // Overflow drops accumulated between sends are published cleanly on an idle poll.
    assert(syslog::configure(target));
    syslog::poll(true, 61000);
    const auto dropped_before = snapshot().dropped;
    for (unsigned i = 0; i < 40; ++i) diagnostics::ram_log.append("overflow burst", 61100 + i);
    for (unsigned i = 0; i < 40; ++i) syslog::poll(true, 62000 + i * 100);
    assert(snapshot().dropped >= dropped_before + 8);
    // Crossing the 32-bit millisecond boundary (~49.7 days) with a 64-bit monotonic clock must
    // keep sending without stalling on next_send.
    constexpr uint64_t pre_wrap  = 0xFFFFFFC0ULL;
    constexpr uint64_t post_wrap = pre_wrap + 100ULL;
    diagnostics::ram_log.append("pre-wrap line", pre_wrap);
    diagnostics::ram_log.append("post-wrap line", post_wrap);
    const auto sent_before_wrap = snapshot().sent;
    syslog::poll(true, pre_wrap);
    assert(snapshot().sent == sent_before_wrap + 1);
    syslog::poll(true, post_wrap);
    assert(snapshot().sent == sent_before_wrap + 2 &&
           packets.back().find("post-wrap line") != std::string::npos);

    // Non-blocking domain resolution lifecycle: Pending -> Resolved -> periodic refresh -> errors.
    {
        syslog::Config domain;
        assert(syslog::parse_config("syslog.example.com", "1514", domain));
        assert(syslog::configure(domain));
        uint64_t t = 0x100001000ULL;

        // 1. Async DNS pending holds buffered logs without dropping, then drains them once
        // resolved.
        diagnostics::ram_log.append("domain buffered line", t);
        diagnostics::LogWindow w;
        assert(diagnostics::ram_log.window(w));
        const auto queued_count  = static_cast<unsigned>(w.last - w.first + 1);
        next_resolve_result      = {syslog::udp::ResolveStatus::Pending, 0, 0};
        const auto resolves_base = resolves;
        const auto sent_base     = sends;
        syslog::poll(true, t);
        assert(resolves == resolves_base + 1 && sends == sent_base);
        assert(snapshot().state == std::string("resolving") && snapshot().error == 0);
        syslog::poll(true, t + 100);
        assert(resolves == resolves_base + 1 && sends == sent_base);
        next_resolve_result = {syslog::udp::ResolveStatus::Resolved, 0xC0000208U, 0};
        t += 200;
        for (unsigned i = 0; i < queued_count; ++i) {
            syslog::poll(true, t + i * 100);
        }
        t += (queued_count - 1) * 100;
        assert(sends == sent_base + queued_count && sent_ips.back() == 0xC0000208U);
        assert(packets.back().find("domain buffered line") != std::string::npos);
        assert(snapshot().state == std::string("sending") && snapshot().error == 0);

        // 2. Periodic 60s DNS refresh picks up a rotated IPv4 seamlessly.
        t += 60000;
        next_resolve_result = {syslog::udp::ResolveStatus::Resolved, 0xC0000209U, 0};
        diagnostics::ram_log.append("domain rotated ip", t);
        syslog::poll(true, t);
        assert(resolves == resolves_base + 2 && sent_ips.back() == 0xC0000209U);
        assert(packets.back().find("domain rotated ip") != std::string::npos);
        assert(snapshot().state == std::string("sending"));

        // 3. Refresh failure clears cached IP and sets dns_error with 5s retry backoff.
        t += 60000;
        next_resolve_result = {syslog::udp::ResolveStatus::Failed, 0, EHOSTUNREACH};
        syslog::poll(true, t);
        assert(snapshot().state == std::string("dns_error") && snapshot().error == EHOSTUNREACH);
        const auto resolves_after_fail = resolves;
        syslog::poll(true, t + 4999);
        assert(resolves == resolves_after_fail); // 5s backoff respected
        next_resolve_result = {syslog::udp::ResolveStatus::Resolved, 0xC000020AU, 0};
        t += 5000;
        syslog::poll(true, t);
        assert(resolves == resolves_after_fail + 1 && snapshot().state == std::string("ready") &&
               snapshot().error == 0);

        // 4. Unusable resolved IPv4 (0.0.0.0, 224.0.0.1, 255.255.255.255) is rejected safely.
        for (uint32_t bad_ip : {0x00000000U, 0xE0000001U, 0xFFFFFFFFU}) {
            t += 60000;
            next_resolve_result = {syslog::udp::ResolveStatus::Resolved, bad_ip, 0};
            syslog::poll(true, t);
            assert(snapshot().state == std::string("dns_error") && snapshot().error == EINVAL);
            t += 5000;
            next_resolve_result = {syslog::udp::ResolveStatus::Resolved, 0xC000020BU, 0};
            syslog::poll(true, t);
            assert(snapshot().state == std::string("ready"));
        }

        // 5. Async DNS timeout after 15s cancels resolution and reports ETIMEDOUT.
        t += 60000;
        next_resolve_result    = {syslog::udp::ResolveStatus::Pending, 0, 0};
        const auto cancel_base = cancel_resolves;
        syslog::poll(true, t);
        assert(cancel_resolves == cancel_base);
        syslog::poll(true, t + 14999);
        assert(cancel_resolves == cancel_base);
        t += 15000;
        syslog::poll(true, t);
        assert(cancel_resolves == cancel_base + 1 && snapshot().state == std::string("dns_error") &&
               snapshot().error == ETIMEDOUT);

        // 6. Send error on domain target keeps send_error for 5s, then re-resolves on retry.
        t += 5000;
        next_resolve_result = {syslog::udp::ResolveStatus::Resolved, 0xC000020CU, 0};
        syslog::poll(true, t);
        assert(snapshot().state == std::string("ready"));
        send_failure = true;
        t += 100;
        diagnostics::ram_log.append("domain send fail", t);
        syslog::poll(true, t);
        assert(snapshot().state == std::string("send_error") && snapshot().error == ENOBUFS);
        const auto resolves_at_send_err = resolves;
        syslog::poll(true, t + 100);
        assert(snapshot().state == std::string("send_error") && resolves == resolves_at_send_err);
        send_failure        = false;
        next_resolve_result = {syslog::udp::ResolveStatus::Resolved, 0xC000020DU, 0};
        t += 5000;
        diagnostics::ram_log.append("domain send recovered", t);
        syslog::poll(true, t);
        assert(resolves == resolves_at_send_err + 1 && sent_ips.back() == 0xC000020DU &&
               snapshot().state == std::string("sending") && snapshot().error == 0);

        // 7. Wi-Fi disconnect and re-configure cancel in-flight resolution cleanly.
        t += 60000;
        next_resolve_result    = {syslog::udp::ResolveStatus::Pending, 0, 0};
        const auto cancel_wifi = cancel_resolves;
        syslog::poll(true, t);
        syslog::poll(false, t + 100);
        assert(cancel_resolves >= cancel_wifi + 1 &&
               snapshot().state == std::string("waiting_wifi"));
        syslog::poll(true, t + 200);
        assert(snapshot().state == std::string("resolving"));
        syslog::Config other_domain;
        assert(syslog::parse_config("other.example.com", "514", other_domain));
        assert(syslog::configure(other_domain));
        const auto cancel_reconfig = cancel_resolves;
        next_resolve_result        = {syslog::udp::ResolveStatus::Resolved, 0xC000020EU, 0};
        syslog::poll(true, t + 300);
        assert(cancel_resolves == cancel_reconfig + 1 &&
               snapshot().state == std::string("sending") && sent_ips.back() == 0xC000020EU);
    }

    // 8. Advisory non-blocking TCP reachability probe lifecycle (hold, async completion, timeout,
    //    quiesce, disconnect, DNS failure, send_error) without delaying UDP forwarding.
    {
        uint64_t       t = 0x100200000ULL;
        syslog::Config probe_cfg;
        assert(syslog::parse_config("192.0.2.42", "514", probe_cfg));
        assert(syslog::configure(probe_cfg));
        const auto sent_base = sends;

        // 8a. Async Pending never blocks UDP delivery, and transitions to reachable on completion.
        next_start_probe_result = {syslog::udp::ProbeStatus::Pending, -1, 0};
        next_poll_probe_result  = {syslog::udp::ProbeStatus::Pending, -1, 0};
        const auto starts_a     = probe_starts;
        t += 1000;
        diagnostics::ram_log.append("udp flows while tcp pending", t);
        syslog::poll(true, t);
        assert(probe_starts == starts_a + 1 && probed_ips.back() == 0xC000022AU);
        assert(open_mock_probe_fd >= 0);
        assert(sends == sent_base + 1 && snapshot().state == std::string("sending") &&
               !snapshot().reachable && snapshot().probe_reason == syslog::ProbeReason::Pending);

        t += 200;
        next_poll_probe_result = {syslog::udp::ProbeStatus::Reachable, -1, 0};
        syslog::poll(true, t);
        assert(open_mock_probe_fd < 0 && snapshot().reachable &&
               snapshot().probe_reason == syslog::ProbeReason::Ok && snapshot().probe_error == 0);

        // Positive result is held for 60s before re-probing.
        const auto starts_hold = probe_starts;
        syslog::poll(true, t + 59999);
        assert(probe_starts == starts_hold && snapshot().reachable);
        t += 60000;
        syslog::poll(true, t);
        assert(probe_starts == starts_hold + 1 && open_mock_probe_fd >= 0);

        // 8b. OTA quiesce closes the open TCP probe socket immediately; resume starts a fresh one.
        const auto closes_quiesce = probe_closes;
        syslog::quiesce();
        assert(open_mock_probe_fd < 0 && probe_closes == closes_quiesce + 1);

        // 8c. Timeout after 800ms closes probe socket, sets reachable=false, waits 10s to retry,
        //     while UDP forwarding continues unobstructed.
        next_poll_probe_result = {syslog::udp::ProbeStatus::Pending, -1, 0};
        t += 100;
        syslog::poll(true, t);
        assert(open_mock_probe_fd >= 0);
        syslog::poll(true, t + 799);
        assert(open_mock_probe_fd >= 0);
        const auto closes_timeout = probe_closes;
        t += 800;
        syslog::poll(true, t);
        assert(open_mock_probe_fd < 0 && probe_closes == closes_timeout + 1 &&
               !snapshot().reachable && snapshot().probe_reason == syslog::ProbeReason::Timeout &&
               snapshot().probe_error == ETIMEDOUT);
        const uint64_t timeout_at     = t;
        const auto     sent_before_8c = sends;
        t += 100; // Advance past the 100ms UDP pacer after the t+799 poll.
        diagnostics::ram_log.append("udp flows while tcp unreachable", t);
        syslog::poll(true, t);
        assert(sends == sent_before_8c + 1 && snapshot().state == std::string("sending") &&
               !snapshot().reachable);

        const auto starts_retry = probe_starts;
        syslog::poll(true, timeout_at + 9999);
        assert(probe_starts == starts_retry);
        next_start_probe_result = {syslog::udp::ProbeStatus::Reachable, -1, 0};
        t                       = timeout_at + 10000;
        syslog::poll(true, t);
        assert(probe_starts == starts_retry + 1 && snapshot().reachable);

        // 8d. Wi-Fi disconnect clears reachable; reconnect probes again.
        t += 100;
        syslog::poll(false, t);
        assert(!snapshot().reachable && snapshot().state == std::string("waiting_wifi") &&
               snapshot().probe_reason == syslog::ProbeReason::NoWifi);

        // 8e. send_error clears reachable and closes any in-flight probe socket.
        t += 200;
        syslog::poll(true, t);
        assert(snapshot().reachable && snapshot().probe_reason == syslog::ProbeReason::Ok);
        t += 60000;
        next_start_probe_result = {syslog::udp::ProbeStatus::Pending, -1, 0};
        syslog::poll(true, t);
        assert(open_mock_probe_fd >= 0);
        send_failure              = true;
        const auto closes_senderr = probe_closes;
        t += 100;
        diagnostics::ram_log.append("tcp probe cleared on send_error", t);
        syslog::poll(true, t);
        assert(open_mock_probe_fd < 0 && probe_closes == closes_senderr + 1 &&
               snapshot().state == std::string("send_error") && !snapshot().reachable &&
               snapshot().probe_reason == syslog::ProbeReason::Unreachable &&
               snapshot().probe_error == ENOBUFS);
        const auto starts_backoff = probe_starts;
        syslog::poll(true, t + 100);
        assert(probe_starts == starts_backoff && open_mock_probe_fd < 0 && !snapshot().reachable);
        send_failure = false;

        // 8f. Domain target probes resolved IP and clears reachable on DNS failure.
        syslog::Config domain_probe_cfg;
        assert(syslog::parse_config("probe.example.com", "1514", domain_probe_cfg));
        assert(syslog::configure(domain_probe_cfg));
        next_resolve_result     = {syslog::udp::ResolveStatus::Resolved, 0xC0000255U, 0};
        next_start_probe_result = {syslog::udp::ProbeStatus::Reachable, -1, 0};
        t += 100;
        syslog::poll(true, t);
        assert(probed_ips.back() == 0xC0000255U && snapshot().reachable &&
               snapshot().probe_reason == syslog::ProbeReason::Ok);
        t += 60000;
        next_resolve_result = {syslog::udp::ResolveStatus::Failed, 0, EHOSTUNREACH};
        syslog::poll(true, t);
        assert(snapshot().state == std::string("dns_error") && !snapshot().reachable &&
               snapshot().probe_reason == syslog::ProbeReason::Dns &&
               snapshot().probe_error == EHOSTUNREACH);

        // 8g. Closed TCP port surfaces Refused immediately without blocking UDP forwarding.
        assert(syslog::parse_config("192.0.2.99", "514", probe_cfg));
        assert(syslog::configure(probe_cfg));
        next_start_probe_result = {syslog::udp::ProbeStatus::Unreachable, -1, ECONNREFUSED};
        t += 100;
        syslog::poll(true, t);
        assert(!snapshot().reachable && snapshot().probe_reason == syslog::ProbeReason::Refused &&
               snapshot().probe_error == ECONNREFUSED);

        // 8h. Synchronous save-time preflight verifies empty bypass, valid targets, failure, and
        // cancel.
        assert(syslog::verify_target(syslog::Config{}, nullptr).reason ==
               syslog::ProbeReason::None);
        syslog::Config bad_port{};
        std::memcpy(bad_port.server, "192.0.2.8", sizeof("192.0.2.8"));
        bad_port.port = 0;
        assert(syslog::verify_target(bad_port, nullptr).reason == syslog::ProbeReason::Unreachable);
        next_save_probe_result  = {syslog::ProbeReason::Refused, ECONNREFUSED, false};
        const auto refused_save = syslog::verify_target(domain_probe_cfg, [] { return false; });
        assert(refused_save.reason == syslog::ProbeReason::Refused && save_probe_calls == 1);
        const auto canceled_save = syslog::verify_target(domain_probe_cfg, [] { return true; });
        assert(canceled_save.cancelled && canceled_save.reason == syslog::ProbeReason::Pending &&
               save_probe_calls == 2);
    }
    assert(open_mock_probe_fd < 0);

    std::puts("Syslog runtime: framing/severity, redaction, disabled/WiFi gates, socket reuse, "
              "bounded drops/backoff, DNS domain resolution, advisory TCP probe and checked "
              "configuration passed");
}
