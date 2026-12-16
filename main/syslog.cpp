// SPDX-License-Identifier: MIT
// Reused-socket, bounded best-effort forwarding follows tesla-key-esp32 main/syslog.cpp,
// commit 8e1273a62cddbcc619082fa6e52bbaa01ca2bfc5. This owner polls the existing
// redacted RAM ring. Transport and trace state belong exclusively to the monitoring IO task.
#include "syslog.hpp"
#include "syslog_store.hpp"
#include "syslog_udp.hpp"
#include "logic/diagnostic_log.hpp"
#include "logic/hcp_trace_log.hpp"
#include <atomic>
#include <cerrno>
#include <cstring>

namespace supramatic::syslog {
namespace {
Snapshot current, published;
struct Desired {
    Config   config;
    bool     storage_error{};
    uint32_t generation{};
};
constexpr size_t desired_word_count = (sizeof(Config) + sizeof(uint32_t) - 1) / sizeof(uint32_t);
std::atomic<uint32_t> desired_words[desired_word_count], desired_generation{};
std::atomic<bool>     desired_error{};
bool                  read_desired(Desired& out) {
    const auto before = desired_generation.load(std::memory_order_acquire);
    if (before & 1U) return false;
    uint32_t words[desired_word_count]{};
    for (size_t i = 0; i < desired_word_count; ++i) words[i] = desired_words[i].load();
    out.storage_error = desired_error.load();
    const auto after  = desired_generation.load(std::memory_order_acquire);
    if (before != after) return false;
    static_assert(sizeof(out.config) <= sizeof(words));
    std::memcpy(&out.config, words, sizeof(out.config));
    out.generation = after;
    return true;
}
void write_desired(const Config& config, bool error) {
    desired_generation.fetch_add(1, std::memory_order_acq_rel);
    uint32_t words[desired_word_count]{};
    std::memcpy(words, &config, sizeof(config));
    for (size_t i = 0; i < desired_word_count; ++i) desired_words[i].store(words[i]);
    desired_error.store(error);
    desired_generation.fetch_add(1, std::memory_order_release);
}
uint32_t applied_generation{}, published_generation{};
void     reset_destination(Snapshot& state, const Desired& next) {
    state.config        = next.config;
    state.storage_error = next.storage_error;
    state.error         = 0;
    state.reachable     = false;
    state.probe_reason  = ProbeReason::None;
    state.probe_error   = 0;
    state.state         = next.storage_error      ? "config_error"
                              : next.config.server[0] ? "waiting_wifi"
                                                      : "disabled";
}
// Configuration publication never performs socket work while holding this lock.

std::atomic_flag         publication = ATOMIC_FLAG_INIT;
std::atomic<bool>        diagnostic_enabled{};
std::atomic<bool>        diagnostic_configuration_loaded{};
diagnostics::HcpTraceLog hcp_trace;
constexpr uint64_t       DNS_REFRESH_MS = 60000;
constexpr uint64_t       DNS_RETRY_MS   = 5000;
constexpr uint64_t       DNS_TIMEOUT_MS = 15000;
int                      socket         = -1;
uint32_t                 resolved_ipv4_host{};
uint64_t                 resolved_at{}, next_resolve{}, resolve_started{};
bool                     resolve_in_flight{};
uint64_t                 next_sequence{}, next_send{};
uint64_t                 next_diagnostic_health{};
bool                     publish_dirty{};
int                      probe_socket = -1;
uint32_t                 probe_ip{};
uint16_t                 probe_port{};
uint64_t                 probe_started{}, probe_checked_at{}, next_probe{};
bool                     probe_hold_active{};
void                     publish() {
    if (publication.test_and_set(std::memory_order_acquire)) {
        publish_dirty = true;
        return;
    }
    published            = current;
    published_generation = applied_generation;
    publish_dirty        = false;
    publication.clear(std::memory_order_release);
}
void close_socket() {
    if (socket >= 0) udp::close(socket);
    socket = -1;
}
void reset_resolution() {
    udp::cancel_resolve();
    resolved_ipv4_host = 0;
    resolved_at        = 0;
    next_resolve       = 0;
    resolve_started    = 0;
    resolve_in_flight  = false;
}
void close_probe_socket() {
    if (probe_socket >= 0) udp::close_probe(probe_socket);
    probe_socket = -1;
}
void set_probe_state(bool next_reachable, ProbeReason next_reason, int next_error) {
    if (current.reachable != next_reachable || current.probe_reason != next_reason ||
        current.probe_error != next_error) {
        current.reachable    = next_reachable;
        current.probe_reason = next_reason;
        current.probe_error  = next_error;
        publish_dirty        = true;
    }
}
void reset_probe(bool clear_state = true) {
    close_probe_socket();
    probe_ip          = 0;
    probe_port        = 0;
    probe_started     = 0;
    probe_checked_at  = 0;
    next_probe        = 0;
    probe_hold_active = false;
    if (clear_state) {
        set_probe_state(false, ProbeReason::None, 0);
    }
}
void advance_reachability_probe(uint32_t ipv4_host, uint16_t port, uint64_t now) {
    if (probe_ip != ipv4_host || probe_port != port) {
        reset_probe();
        probe_ip   = ipv4_host;
        probe_port = port;
    }
    if (probe_socket >= 0) {
        const auto res = udp::poll_probe(probe_socket);
        if (res.status == udp::ProbeStatus::Reachable) {
            probe_socket      = -1;
            probe_checked_at  = now;
            probe_hold_active = true;
            next_probe        = now + kSyslogTcpProbeHoldMs;
            set_probe_state(true, ProbeReason::Ok, 0);
            return;
        }
        if (res.status == udp::ProbeStatus::Unreachable) {
            probe_socket      = -1;
            probe_checked_at  = now;
            probe_hold_active = false;
            next_probe        = now + kSyslogTcpProbeRetryMs;
            set_probe_state(false, syslog_probe_reason_from_errno(res.error), res.error);
            return;
        }
        if (now >= probe_started && (now - probe_started) >= kSyslogTcpProbeTimeoutMs) {
            close_probe_socket();
            probe_checked_at  = now;
            probe_hold_active = false;
            next_probe        = now + kSyslogTcpProbeRetryMs;
            set_probe_state(false, ProbeReason::Timeout, ETIMEDOUT);
        }
        return;
    }
    if (syslog_tcp_probe_hold_active(probe_hold_active, probe_checked_at, now)) return;
    probe_hold_active = false;
    if (now < next_probe) return;
    const auto res = udp::start_probe({ipv4_host, port});
    if (res.status == udp::ProbeStatus::Pending) {
        probe_socket  = res.socket;
        probe_started = now;
        if (!current.reachable && (current.probe_reason == ProbeReason::None ||
                                   current.probe_reason == ProbeReason::NoWifi ||
                                   current.probe_reason == ProbeReason::Dns)) {
            set_probe_state(false, ProbeReason::Pending, 0);
        }
        return;
    }
    probe_checked_at = now;
    if (res.status == udp::ProbeStatus::Reachable) {
        probe_hold_active = true;
        next_probe        = now + kSyslogTcpProbeHoldMs;
        set_probe_state(true, ProbeReason::Ok, 0);
        return;
    }
    next_probe = now + kSyslogTcpProbeRetryMs;
    set_probe_state(false, syslog_probe_reason_from_errno(res.error), res.error);
}
bool apply_desired() {
    Desired next;
    if (!read_desired(next)) return false;
    if (next.generation != applied_generation) {
        close_socket();
        reset_resolution();
        reset_probe(false);
        reset_destination(current, next);
        next_sequence = next_send = 0;
        hcp_trace                 = {};
        next_diagnostic_health    = 0;
        applied_generation        = next.generation;
        publish_dirty             = true;
    }
    return true;
}
} // namespace
bool snapshot(Snapshot& output) {
    if (publication.test_and_set(std::memory_order_acquire)) return false;
    output = published;
    Desired wanted;
    // Never attribute the previous socket's delivery state to a newly saved target.
    if (read_desired(wanted) && wanted.generation != published_generation)
        reset_destination(output, wanted);
    publication.clear(std::memory_order_release);
    return true;
}
void initialize() {
    diagnostic_configuration_loaded.store(false, std::memory_order_release);
    Config     config{};
    const bool failed = load_config(config) != ESP_OK;
    // Startup precedes any IO-task access to this configuration.
    write_desired(config, failed);
    diagnostic_enabled.store(config.server[0] && !failed, std::memory_order_release);
    published_generation = desired_generation.load();
    reset_destination(published, {config, failed, published_generation});
    diagnostic_configuration_loaded.store(true, std::memory_order_release);
}
bool configure(const Config& config) {
    if (!valid_config(config)) return false;
    Snapshot before;
    if (!snapshot(before)) return false;
    if (!before.storage_error && config.port == before.config.port &&
        std::memcmp(config.server, before.config.server, sizeof(config.server)) == 0)
        return true;
    const bool failed = save_config(config) != ESP_OK;
    write_desired(failed ? before.config : config, failed);
    diagnostic_enabled.store(!failed && config.server[0], std::memory_order_release);
    return !failed;
}
VerifyResult verify_target(const Config& config, bool (*cancel)()) {
    if (!config.server[0]) return {ProbeReason::None, 0, false};
    if (!valid_config(config) || !syslog_tcp_probe_port_valid(config.port))
        return {ProbeReason::Unreachable, EINVAL, false};
    return udp::probe_save_target(config, static_cast<uint32_t>(kSyslogSaveDnsTimeoutMs),
                                  static_cast<uint32_t>(kSyslogTcpProbeTimeoutMs), cancel);
}
bool configuration_loaded() {
    return diagnostic_configuration_loaded.load(std::memory_order_acquire);
}
bool configured() { return diagnostic_enabled.load(std::memory_order_acquire); }
void trace_hcp(const GarageObservation& observation, uint64_t now, const char* version,
               const uint8_t* elf, uint64_t precise_now_us) {
    if (!apply_desired()) return;
    hcp_trace.poll(
        configured(), observation, now, version, elf,
        [now](const char* line) {
            char      stamped[256]{};
            const int n = std::snprintf(stamped, sizeof(stamped), "obs_ms=%llu %s",
                                        static_cast<unsigned long long>(now), line);
            diagnostics::ram_log.append(
                n >= 0 && static_cast<unsigned>(n) < sizeof(stamped) ? stamped : line, now);
        },
        precise_now_us);
    if (configured() && now >= next_diagnostic_health) {
        next_diagnostic_health = now + 60000;
        diagnostics::LogWindow window;
        if (diagnostics::ram_log.window(window)) {
            char line[192]{};
            std::snprintf(line, sizeof(line),
                          "SYSLOG_DIAG sent=%u dropped=%u ram_dropped=%u error=%d "
                          "buffered_first=%llu buffered_last=%llu",
                          static_cast<unsigned>(current.sent),
                          static_cast<unsigned>(current.dropped),
                          static_cast<unsigned>(window.dropped), current.error,
                          static_cast<unsigned long long>(window.first),
                          static_cast<unsigned long long>(window.last));
            diagnostics::ram_log.append(line, now);
        }
    }
}
void quiesce() { close_probe_socket(); }
void poll(bool connected, uint64_t now) {
    if (!apply_desired()) return;
    if (current.storage_error) connected = false;
    if (!current.config.server[0] || !connected) {
        close_socket();
        reset_resolution();
        reset_probe();
        if (current.config.server[0] && !current.storage_error && !connected) {
            set_probe_state(false, ProbeReason::NoWifi, 0);
        }
        const char* next_state = current.storage_error      ? "config_error"
                                 : current.config.server[0] ? "waiting_wifi"
                                                            : "disabled";
        const bool  changed    = std::strcmp(current.state, next_state) != 0;
        current.state          = next_state;
        if (changed || publish_dirty) publish();
        return;
    }
    uint32_t target_ipv4_host{};
    if (parse_ipv4_host(current.config.server, target_ipv4_host)) {
        if (std::strcmp(current.state, "waiting_wifi") == 0) {
            current.state = "ready";
            publish_dirty = true;
        }
    } else {
        auto apply_resolved = [&](uint32_t ipv4_host) {
            if (is_usable_ipv4_host(ipv4_host)) {
                resolved_ipv4_host = ipv4_host;
                resolved_at        = now;
                resolve_in_flight  = false;
                current.error      = 0;
                if (std::strcmp(current.state, "waiting_wifi") == 0 ||
                    std::strcmp(current.state, "resolving") == 0 ||
                    std::strcmp(current.state, "dns_error") == 0 ||
                    std::strcmp(current.state, "send_error") == 0) {
                    current.state = "ready";
                }
                publish_dirty = true;
                return;
            }
            close_socket();
            reset_probe();
            set_probe_state(false, ProbeReason::Dns, EINVAL);
            resolved_ipv4_host = 0;
            resolve_in_flight  = false;
            next_resolve       = now + DNS_RETRY_MS;
            current.error      = EINVAL;
            current.state      = "dns_error";
            publish_dirty      = true;
        };
        auto apply_dns_failure = [&](int err) {
            close_socket();
            reset_probe();
            const int dns_err = err ? err : EHOSTUNREACH;
            set_probe_state(false, ProbeReason::Dns, dns_err);
            resolved_ipv4_host = 0;
            resolve_in_flight  = false;
            next_resolve       = now + DNS_RETRY_MS;
            current.error      = dns_err;
            current.state      = "dns_error";
            publish_dirty      = true;
        };

        if (resolve_in_flight) {
            const auto res = udp::resolve(current.config.server, false);
            if (res.status == udp::ResolveStatus::Resolved) {
                apply_resolved(res.ipv4_host);
            } else if (res.status == udp::ResolveStatus::Failed) {
                apply_dns_failure(res.error);
            } else if (now >= resolve_started && now - resolve_started >= DNS_TIMEOUT_MS) {
                udp::cancel_resolve();
                apply_dns_failure(ETIMEDOUT);
            }
        } else if ((!resolved_ipv4_host && now >= next_resolve) ||
                   (resolved_ipv4_host && now >= resolved_at &&
                    now - resolved_at >= DNS_REFRESH_MS)) {
            const auto res = udp::resolve(current.config.server, true);
            if (res.status == udp::ResolveStatus::Resolved) {
                apply_resolved(res.ipv4_host);
            } else if (res.status == udp::ResolveStatus::Pending) {
                resolve_in_flight = true;
                resolve_started   = now;
                if (!resolved_ipv4_host && std::strcmp(current.state, "resolving") != 0) {
                    current.state = "resolving";
                    publish_dirty = true;
                }
            } else {
                apply_dns_failure(res.error);
            }
        }

        if (!resolved_ipv4_host) {
            if (publish_dirty) publish();
            return;
        }
        target_ipv4_host = resolved_ipv4_host;
    }
    if (std::strcmp(current.state, "send_error") != 0 || now >= next_send) {
        advance_reachability_probe(target_ipv4_host, current.config.port, now);
    }
    if (publish_dirty) publish();
    if (now < next_send) return;
    next_send = now + 100; // At most ten datagrams/second, including after a queued burst.
    diagnostics::LogWindow window;
    if (!diagnostics::ram_log.window(window)) return;
    if (!next_sequence) next_sequence = window.first;
    if (next_sequence && next_sequence < window.first) {
        current.dropped += static_cast<uint32_t>(window.first - next_sequence);
        next_sequence = window.first;
        publish_dirty = true;
    }
    if (!next_sequence || next_sequence > window.last) {
        if (publish_dirty) publish();
        return;
    }
    diagnostics::LogEntry entry;
    if (!diagnostics::ram_log.read(next_sequence, entry)) return;
    ++next_sequence;
    char       packet[320]{};
    const auto bytes = encode(packet, sizeof(packet), entry.text);
    if (!bytes) return;
    if (socket < 0) socket = udp::open();
    const udp::Endpoint endpoint{target_ipv4_host, current.config.port};
    const int           count = socket < 0 ? -1 : udp::send(socket, endpoint, packet, bytes);
    const int           error = count < 0 ? errno : EIO;
    if (count != static_cast<int>(bytes)) {
        ++current.dropped;
        current.error = error;
        current.state = "send_error";
        close_socket();
        reset_probe();
        set_probe_state(false, ProbeReason::Unreachable, error);
        next_send = now + 5000; // No error logging feedback loop or per-line reconnect storm.
        if (!is_ipv4_address(current.config.server)) {
            udp::cancel_resolve();
            resolve_in_flight  = false;
            resolved_ipv4_host = 0;
            next_resolve       = now + DNS_RETRY_MS;
        }
    } else {
        ++current.sent;
        current.error = 0;
        current.state = "sending"; // UDP acceptance is not collector acknowledgement.
    }
    publish();
}
} // namespace supramatic::syslog
