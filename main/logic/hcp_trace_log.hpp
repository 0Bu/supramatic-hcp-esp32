// SPDX-License-Identifier: MIT
#pragma once
#include "garage_state.hpp"
#include "hcp_rtu.hpp"
#include "hcp_startup_evidence.hpp"
#include <cstdio>
#include <cstring>
#include <type_traits>
namespace supramatic::diagnostics {
struct FeedbackDropEvent {
    uint16_t raw_state{};
    uint32_t packed{};
};

inline const char* trace_register(char (&hex)[5], bool present, uint16_t value) noexcept {
    if (!present) return "na";
    std::snprintf(hex, sizeof(hex), "%04x", static_cast<unsigned>(value));
    return hex;
}

template <class Sink> void print_feedback_drop(uint16_t reg2, uint32_t packed, Sink sink) {
    const unsigned count = packed & 0xffU;
    const unsigned flags = static_cast<unsigned>(packed >> 8U);
    char           reg1_hex[5], reg2_hex[5];
    sink("HCP_FEEDBACK_DROP reg1=%s reg2=%s count=%u valid=%u%u%u%u bus=%u healthy=%u\n",
         trace_register(reg1_hex, count > 1, static_cast<uint16_t>(packed >> 16U)),
         trace_register(reg2_hex, count > 2, reg2), count, flags & 1U, (flags >> 1U) & 1U,
         (flags >> 2U) & 1U, (flags >> 3U) & 1U, (flags >> 4U) & 1U, (flags >> 5U) & 1U);
}

// Edge-triggered tracker for feedback validity drops on the 10 ms bus worker.
// Stays quiet until live healthy 9-register feedback is observed (bench mode).
class FeedbackDropTracker {
public:
    bool observe(const GarageSnapshot& s, bool healthy, FeedbackDropEvent& out) noexcept {
        const uint32_t valid_mask = (s.state_valid ? 1U : 0U) | (s.position_valid ? 2U : 0U) |
                                    (s.light_valid ? 4U : 0U) | (s.actuator_error_valid ? 8U : 0U);
        const bool normal = healthy && s.bus_seen && valid_mask == 0xfU &&
                            s.state != DoorState::Unknown && s.raw_register_count == 9;
        if (normal) {
            armed_          = true;
            in_drop_        = false;
            last_packed_    = 0;
            last_raw_state_ = 0;
            return false;
        }
        if (!armed_) return false;
        const uint16_t reg2   = s.raw_registers[2];
        const uint32_t packed = s.raw_register_count | (valid_mask << 8U) |
                                (s.bus_seen ? 0x1000U : 0U) | (healthy ? 0x2000U : 0U) |
                                (static_cast<uint32_t>(s.raw_registers[1]) << 16U);
        if (in_drop_ && packed == last_packed_ && reg2 == last_raw_state_) return false;
        in_drop_        = true;
        last_packed_    = packed;
        last_raw_state_ = reg2;
        out             = {reg2, packed};
        return true;
    }

private:
    bool     armed_{}, in_drop_{};
    uint16_t last_raw_state_{};
    uint32_t last_packed_{};
};

// Monitoring IO-task formatter only: no bus writes, network operations or dynamic storage.
class HcpTraceLog {
public:
    template <class Sink>
    void poll(bool enabled, const GarageObservation& o, uint64_t now, const char* version,
              const uint8_t* elf, Sink sink, uint64_t precise_now_us = 0) {
        if (!enabled) {
            // A new Syslog episode needs identity and retained evidence again.
            // No formatting or sink work is performed while diagnostics are off.
            started_ = false;
            return;
        }
        const auto  now_us = precise_now_us ? precise_now_us : now * 1000;
        const auto& t      = o.transport;
        const auto& u      = t.ulp;
        if (!started_ || cookie_ != u.cookie) {
            started_             = true;
            cookie_              = u.cookie;
            raw_kind_            = 0;
            startup_bytes_       = 0;
            feedback_seen_       = false;
            anomaly_seen_        = false;
            next_feedback_       = 0;
            next_anomaly_        = 0;
            next_anomaly_change_ = 0;
            last_anomaly_count_  = 0;
            last_anomaly_valid_  = 0;
            last_anomaly_reg1_   = 0;
            last_anomaly_reg2_   = 0;
            next_summary_ = next_change_ = 0;
            char digest[65]{};
            if (elf)
                for (unsigned i = 0; i < 32; ++i)
                    std::snprintf(digest + i * 2, 3, "%02x", static_cast<unsigned>(elf[i]));
            emit(sink, "HCP_DIAG_BEGIN version=%.31s elf=%s cookie=%u entries=%u up_ms=%llu",
                 version ? version : "unknown", digest, u.cookie, u.entries,
                 static_cast<unsigned long long>(now));
            emit(
                sink,
                "HCP_DIAG_START cold=%u verify_us=%u arm_us=%llu ready_us=%llu first_reply_us=%llu",
                static_cast<unsigned>(u.cold_start), u.code_verify_us,
                static_cast<unsigned long long>(u.arm_published_uptime_us),
                static_cast<unsigned long long>(u.attach_ready_uptime_us),
                static_cast<unsigned long long>(u.first_reply_observed_uptime_us));
        }
        if (u.startup_frame_bytes && u.startup_frame_bytes != startup_bytes_) {
            startup_bytes_ = u.startup_frame_bytes;
            emit(sink, "HCP_RX_STARTUP cookie=%u bytes=%u quarantined=1 integrity=unverified",
                 u.cookie, startup_bytes_);
        }
        const uint8_t kind = t.first_error_kind == 2 ? 2 : 1;
        if (t.first_error_size && raw_kind_ != kind) {
            raw_kind_ = kind;
            char           hex[129]{};
            const unsigned size = t.first_error_size < 64 ? t.first_error_size : 64;
            for (unsigned i = 0; i < size; ++i)
                std::snprintf(hex + i * 2, 3, "%02x", static_cast<unsigned>(t.first_error[i]));
            emit(sink, "%s cookie=%u bytes=%u retained=%u hex=%s",
                 kind == 2 ? "HCP_RX_STARTUP_RAW" : "HCP_RX_ERROR", u.cookie,
                 static_cast<unsigned>(t.first_error_size),
                 static_cast<unsigned>(!t.first_error_time_valid), hex);
            const auto evidence = inspect_startup_ascii(t.first_error, t.first_error_size);
            if (kind == 2) {
                emit(sink, "HCP_RX_STARTUP_INTEGRITY cookie=%u verified=0 crc=not_applicable",
                     u.cookie);
                if (evidence.decoded) {
                    char decoded[63]{};
                    for (unsigned i = 0; i < evidence.size; ++i)
                        std::snprintf(decoded + i * 2, 3, "%02x",
                                      static_cast<unsigned>(evidence.bytes[i]));
                    emit(sink,
                         "HCP_RX_STARTUP_HEX cookie=%u body=%s crc8_poly07_initf3_match=%u "
                         "calculated=%02x received=%02x suffix_bytes=%u protocol_verified=0",
                         u.cookie, decoded, static_cast<unsigned>(evidence.checksum_match),
                         static_cast<unsigned>(evidence.calculated),
                         static_cast<unsigned>(evidence.received),
                         static_cast<unsigned>(evidence.suffix_size));
                } else {
                    emit(sink, "HCP_RX_STARTUP_HEX cookie=%u decoded=0 protocol_verified=0",
                         u.cookie);
                }
            } else if (size >= 4)
                emit(sink,
                     "HCP_RX_CRC cookie=%u raw_addr=%u raw_fc=%u calculated=%04x received=%04x "
                     "residue=%04x",
                     u.cookie, static_cast<unsigned>(t.first_error[0]),
                     static_cast<unsigned>(t.first_error[1]),
                     static_cast<unsigned>(hcp::crc16(t.first_error, size - 2)),
                     static_cast<unsigned>(t.first_error[size - 2] |
                                           (t.first_error[size - 1] << 8U)),
                     static_cast<unsigned>(hcp::crc16(t.first_error, size)));
            // This interpretation never changes the retained CRC classification,
            // quarantine lifetime, command admission or response generation.
            if (evidence.decoded)
                emit(
                    sink,
                    "HCP_RX_ENVELOPE_SHAPE cookie=%u context=%s body_bytes=%u hcp1_expected=%u "
                    "hcp1_length_match=%u crc8_match=%u suffix_soh=%u suffix_lf=%u suffix_other=%u "
                    "protocol_verified=0",
                    u.cookie, kind == 2 ? "startup" : "crc", static_cast<unsigned>(evidence.size),
                    static_cast<unsigned>(evidence.hcp1_expected_size),
                    static_cast<unsigned>(evidence.hcp1_length_match),
                    static_cast<unsigned>(evidence.checksum_match),
                    static_cast<unsigned>(evidence.suffix_soh),
                    static_cast<unsigned>(evidence.suffix_lf),
                    static_cast<unsigned>(evidence.suffix_other));
            const unsigned count = t.first_error_trace_count < 31 ? t.first_error_trace_count : 31;
            for (unsigned first = 0; first < count; first += 8) {
                char           values[49]{};
                unsigned       at  = 0;
                const unsigned end = first + 8 < count ? first + 8 : count;
                for (unsigned i = first; i < end; ++i) {
                    const int n = std::snprintf(
                        values + at, sizeof(values) - at, "%s%u", i == first ? "" : ",",
                        static_cast<unsigned>(t.first_error_start_deltas[i]));
                    if (n < 0 || static_cast<unsigned>(n) >= sizeof(values) - at) break;
                    at += n;
                }
                emit(sink,
                     "HCP_RX_TIMING cookie=%u kind=%s part=%u bit_cycles=%u quantum=%u "
                     "last_quantum=1 "
                     "idle_cycles=%u deltas=%s",
                     u.cookie, kind == 2 ? "startup" : "crc", first / 8, u.bit_cycles,
                     static_cast<unsigned>(t.first_error_trace_quantum), t.first_error_idle_cycles,
                     values);
            }
        }
        const auto& g = o.garage;
        if (g.raw_register_count == 9 &&
            observation_fresh(g.raw_feedback_valid, g.last_broadcast_us, now_us, bus_max_age_us) &&
            now >= next_feedback_ &&
            (!feedback_seen_ || now >= next_summary_ ||
             std::memcmp(last_registers_, g.raw_registers + 1, sizeof(last_registers_)) != 0)) {
            feedback_seen_ = true;
            next_feedback_ = now + 1000;
            std::memcpy(last_registers_, g.raw_registers + 1, sizeof(last_registers_));
            emit(sink,
                 "HCP_FEEDBACK_RAW cookie=%u age_ms=%u "
                 "regs=%04x,%04x,%04x,%04x,%04x,%04x,%04x,%04x,%04x",
                 u.cookie, static_cast<unsigned>((now_us - g.last_broadcast_us) / 1000),
                 static_cast<unsigned>(g.raw_registers[0]),
                 static_cast<unsigned>(g.raw_registers[1]),
                 static_cast<unsigned>(g.raw_registers[2]),
                 static_cast<unsigned>(g.raw_registers[3]),
                 static_cast<unsigned>(g.raw_registers[4]),
                 static_cast<unsigned>(g.raw_registers[5]),
                 static_cast<unsigned>(g.raw_registers[6]),
                 static_cast<unsigned>(g.raw_registers[7]),
                 static_cast<unsigned>(g.raw_registers[8]));
        }
        const bool unexpected_count = g.raw_register_count > 0 && g.raw_register_count != 9;
        const bool anomaly_invalid =
            g.bus_seen && g.raw_register_count == 9 &&
            (!g.state_valid || g.state == DoorState::Unknown || !g.position_valid ||
             !g.light_valid || !g.actuator_error_valid);
        if ((unexpected_count || anomaly_invalid) &&
            observation_fresh(g.raw_feedback_valid, g.last_broadcast_us, now_us, bus_max_age_us)) {
            const uint8_t valid_mask = static_cast<uint8_t>(
                (g.state_valid ? 1U : 0U) | (g.position_valid ? 2U : 0U) |
                (g.light_valid ? 4U : 0U) | (g.actuator_error_valid ? 8U : 0U));
            const bool signature_changed =
                !anomaly_seen_ || g.raw_register_count != last_anomaly_count_ ||
                valid_mask != last_anomaly_valid_ || g.raw_registers[1] != last_anomaly_reg1_ ||
                g.raw_registers[2] != last_anomaly_reg2_;
            if (now >= next_anomaly_ || (signature_changed && now >= next_anomaly_change_)) {
                anomaly_seen_        = true;
                next_anomaly_        = now + 1000;
                next_anomaly_change_ = now + 250;
                last_anomaly_count_  = g.raw_register_count;
                last_anomaly_valid_  = valid_mask;
                last_anomaly_reg1_   = g.raw_registers[1];
                last_anomaly_reg2_   = g.raw_registers[2];
                char reg2_hex[5];
                emit(sink,
                     "HCP_FEEDBACK_ANOMALY cookie=%u count=%u valid=%u%u%u%u raw_state=%s "
                     "pos=%u regs=%04x,%04x,%04x,%04x,%04x,%04x,%04x,%04x,%04x",
                     u.cookie, static_cast<unsigned>(g.raw_register_count), g.state_valid ? 1U : 0U,
                     g.position_valid ? 1U : 0U, g.light_valid ? 1U : 0U,
                     g.actuator_error_valid ? 1U : 0U,
                     trace_register(reg2_hex, g.raw_register_count > 2, g.raw_registers[2]),
                     g.raw_register_count > 1 && g.position_valid
                         ? static_cast<unsigned>(g.position_200)
                         : 255U,
                     static_cast<unsigned>(g.raw_registers[0]),
                     static_cast<unsigned>(g.raw_registers[1]),
                     static_cast<unsigned>(g.raw_registers[2]),
                     static_cast<unsigned>(g.raw_registers[3]),
                     static_cast<unsigned>(g.raw_registers[4]),
                     static_cast<unsigned>(g.raw_registers[5]),
                     static_cast<unsigned>(g.raw_registers[6]),
                     static_cast<unsigned>(g.raw_registers[7]),
                     static_cast<unsigned>(g.raw_registers[8]));
            }
        } else {
            anomaly_seen_ = false;
        }
        const auto&    c      = o.counters;
        const uint64_t errors = static_cast<uint64_t>(c.crc_errors) + c.malformed_frames +
                                t.parity_errors + t.frame_errors + t.rx_overflows +
                                t.rx_driver_errors + t.tx_errors + u.pin_faults + u.stack_faults +
                                u.rx_timing_errors + u.tx_timing_errors;
        if (now < next_summary_ && (errors == errors_ || now < next_change_)) return;
        errors_       = errors;
        next_change_  = now + 1000;
        next_summary_ = now + 60000;
        emit(sink,
             "HCP_DIAG_BUS cookie=%u crc=%u malformed=%u parity=%u framing=%u overflow=%u pin=%u "
             "stack=%u foreign=%u exceptions=%u",
             u.cookie, c.crc_errors, c.malformed_frames, t.parity_errors, t.frame_errors,
             t.rx_overflows, u.pin_faults, u.stack_faults, c.foreign_frames, c.exceptions);
        emit(sink,
             "HCP_DIAG_TRAFFIC cookie=%u status=%u scans=%u rx_fault=%u tx_fault=%u rx_max=%u "
             "tx_max=%u gap_ticks=%u fresh=%u",
             u.cookie, c.status_polls, c.scan_polls, u.rx_timing_errors, u.tx_timing_errors,
             u.rx_max_late, u.tx_max_late, u.max_status_gap_ticks,
             static_cast<unsigned>(bus_contact_fresh(o, now_us)));
        const auto& sampling = u.report_sampling;
        if (sampling.enabled)
            emit(sink, "HCP_DIAG_REPORT cookie=%u reads=%u failures=%u streak=%u age_us=%u",
                 u.cookie, sampling.reads, sampling.failures, sampling.failure_streak,
                 sampling.age_us);
        emit(sink,
             "HCP_DIAG_TX cookie=%u generated=%u completed=%u errors=%u expired_intents=%u "
             "wire_ack=unknown",
             u.cookie, c.replies, t.replies, t.tx_errors, t.expired_intents);
    }

private:
    template <class T> static auto printable(T value) {
        if constexpr (std::is_same<T, uint32_t>::value)
            return static_cast<unsigned>(value);
        else
            return value;
    }
    template <class Sink, class... Args>
    static void emit(Sink& sink, const char* format, Args... args) {
        char      line[256]{};
        const int n = std::snprintf(line, sizeof(line), format, printable(args)...);
        if (n >= 0 && static_cast<unsigned>(n) < sizeof(line))
            sink(line);
        else
            sink("HCP_DIAG format_limit");
    }
    bool     started_{}, feedback_seen_{}, anomaly_seen_{};
    uint8_t  raw_kind_{}, last_anomaly_count_{}, last_anomaly_valid_{};
    uint32_t cookie_{}, startup_bytes_{};
    uint16_t last_registers_[8]{}, last_anomaly_reg1_{}, last_anomaly_reg2_{};
    uint64_t errors_{}, next_summary_{}, next_change_{}, next_feedback_{}, next_anomaly_{},
        next_anomaly_change_{};
};
} // namespace supramatic::diagnostics
