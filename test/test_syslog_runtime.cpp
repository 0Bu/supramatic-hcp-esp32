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
unsigned                 opens{}, closes{}, sends{}, saves{};
bool                     open_failure{}, send_failure{}, storage_failure{};
syslog::Config           saved;
std::vector<std::string> packets;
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
int syslog::udp::send(int fd, const Config& target, const char* data, size_t bytes) {
    assert(fd == 7 && target.server[0] && target.port);
    ++sends;
    if (send_failure) {
        errno = ENOBUFS;
        return -1;
    }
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
                    "http://a", "192.0.2.1\n", "a.local", "1..2.3"}) {
        auto before = target;
        assert(!syslog::parse_config(ip, "514", target));
        assert(std::memcmp(&before, &target, sizeof(target)) == 0);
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
    std::puts("Syslog runtime: framing/severity, redaction, disabled/WiFi gates, socket reuse, "
              "bounded drops/backoff and checked configuration passed");
}
