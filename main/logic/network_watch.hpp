// SPDX-License-Identifier: AGPL-3.0-only
// Gateway evidence policy adapted from Daikin (MIT); see docs/REUSE.md.
#pragma once
#include <cstdint>

namespace supramatic::network {
enum class Action : uint8_t { None, StartDhcp, Reassociate };
enum class Reason : uint8_t {
    None,
    DhcpStopped,
    LeaseTimeout,
    AssociationTimeout,
    GatewaySilent,
    ProbeUnavailable
};
enum class Probe : uint8_t { Unknown, Reachable, Silent, Unavailable };
struct Recovery {
    Action action{};
    Reason reason{};
};
struct Snapshot {
    bool        associated{}, lease{}, gateway_verified{};
    int         rssi{}, last_disconnect_reason{};
    uint8_t     channel{};
    char        ssid[33]{};
    const char* wifi_standard{};
    uint32_t    leases{}, reconnects{}, lease_losses{}, recovery_requests{}, recovery_failures{};
    uint32_t    dhcp_restarts{}, probes{}, probe_failures{};
    Probe       probe{};
    Reason      recovery{};
    uint64_t    probe_at_ms{};
};
struct LinkWatch {
    uint8_t  silent{}, blind{};
    bool     consumed{};
    Recovery observe(Probe probe, bool verified, bool service_fault = false) {
        if (probe == Probe::Reachable) {
            silent = blind = 0;
            consumed       = false;
            return {};
        }
        if (probe == Probe::Silent) {
            blind = 0;
            if (silent < 2) ++silent;
        } else if (probe == Probe::Unavailable) {
            if (blind < 10) ++blind;
        }
        if (!consumed && verified && service_fault && (silent >= 2 || blind >= 10)) {
            consumed = true;
            return {Action::Reassociate,
                    silent >= 2 ? Reason::GatewaySilent : Reason::ProbeUnavailable};
        }
        return {};
    }
};
struct LeaseWatch {
    bool     waiting{}, associating{};
    uint64_t since{}, dhcp_at{}, attempt_at{};
    uint32_t association{};
    Recovery observe(uint64_t now, bool associated, bool leased, bool dhcp_running, bool attempting,
                     uint32_t generation, bool blocked) {
        if (blocked || leased) {
            *this = {};
            return {};
        }
        if (!associated) {
            waiting = false;
            if (!attempting) {
                associating = false;
                return {};
            }
            if (!associating) {
                associating = true;
                attempt_at  = now;
            }
            if (now - attempt_at < 45000) return {};
            attempt_at = now;
            return {Action::Reassociate, Reason::AssociationTimeout};
        }
        associating = false;
        if (!waiting || generation != association) {
            waiting     = true;
            association = generation;
            since       = now;
            dhcp_at     = now + 10000;
        }
        if (now - since >= 60000) {
            since   = now;
            dhcp_at = now + 10000;
            return {Action::Reassociate, Reason::LeaseTimeout};
        }
        if (!dhcp_running && now >= dhcp_at) {
            dhcp_at = now + 30000;
            return {Action::StartDhcp, Reason::DhcpStopped};
        }
        return {};
    }
};
inline const char* reason_name(Reason reason) {
    switch (reason) {
    case Reason::DhcpStopped:
        return "dhcp_stopped";
    case Reason::LeaseTimeout:
        return "lease_timeout";
    case Reason::AssociationTimeout:
        return "association_timeout";
    case Reason::GatewaySilent:
        return "gateway_silent";
    case Reason::ProbeUnavailable:
        return "probe_unavailable";
    default:
        return "none";
    }
}
inline const char* probe_name(Probe probe) {
    switch (probe) {
    case Probe::Reachable:
        return "reachable";
    case Probe::Silent:
        return "silent";
    case Probe::Unavailable:
        return "unavailable";
    default:
        return "unknown";
    }
}
} // namespace supramatic::network
