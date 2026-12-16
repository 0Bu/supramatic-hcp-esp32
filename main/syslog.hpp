// SPDX-License-Identifier: MIT
#pragma once
#include "logic/syslog_policy.hpp"
#include <cstdint>

namespace supramatic {
struct GarageObservation;
}
namespace supramatic::syslog {
struct Snapshot {
    Config      config;
    const char* state = "disabled";
    uint32_t    sent{}, dropped{};
    int         error{};
    bool        storage_error{};
    bool        reachable{};
    ProbeReason probe_reason = ProbeReason::None;
    int         probe_error{};
};
// The setup owner alone loads/saves configuration; the independent IO task owns UDP.
// Poll reads the existing redacted RAM ring; log producers never perform network I/O.
void         initialize();
bool         configure(const Config& config);
VerifyResult verify_target(const Config& config, bool (*cancel)() = nullptr);
void         poll(bool connected, uint64_t now_ms);
void         quiesce();
bool         snapshot(Snapshot& output); // bounded try-copy; never waits for the owner
bool         configuration_loaded();
bool         configured(); // Lock-free diagnostic gate, independent of current Wi-Fi delivery.
void         trace_hcp(const GarageObservation& observation, uint64_t now_ms, const char* version,
                       const uint8_t* elf_sha256,
                       uint64_t precise_now_us = 0); // IO task only; appends to the redacted RAM ring.
} // namespace supramatic::syslog
