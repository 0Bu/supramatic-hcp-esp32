// SPDX-License-Identifier: MIT
#pragma once
#include "diagnostic_log.hpp"
#include "garage_state.hpp"
#include "../monitoring.hpp"
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace supramatic::diagnostics {
struct SystemInfo {
    const char* version{};
    const char* board{};
    const char* reset_reason{};
    const char* elf_sha256{};
    uint64_t    uptime_ms{}, uptime_us{};
    uint32_t    free_internal{}, minimum_internal{}, largest_internal{};
    uint32_t    owner_stack_free{}, http_stack_free{}, owner_age_ms{};
    bool        owner_seen{};
};
struct CrashInfo {
    const char* status      = "none";
    const char* build_match = "unknown";
    int         error{};
    uint32_t    bytes{}, pc{}, backtrace[16]{};
    size_t      depth{};
    bool        backtrace_corrupt{};
    char        elf_sha256[65]{}, task[17]{};
};

// A bounded streaming writer; send failures stop serialization, including slow/disconnected HTTP.
class JsonWriter {
public:
    using Send = bool (*)(void*, const char*, size_t);
    JsonWriter(Send send, void* context) : send_(send), context_(context) {}
    void text(const char* text) {
        for (; *text && ok_; ++text) character(*text);
    }
    void format(const char* format, ...) __attribute__((format(printf, 2, 3))) {
        if (!ok_) return;
        char    value[512]{};
        va_list args;
        va_start(args, format);
        const int size = std::vsnprintf(value, sizeof(value), format, args);
        va_end(args);
        if (size < 0 || static_cast<size_t>(size) >= sizeof(value)) {
            ok_ = false;
            return;
        }
        text(value);
    }
    void string(const char* value) {
        character('"');
        if (value) {
            for (; *value && ok_; ++value) {
                const auto c = static_cast<unsigned char>(*value);
                if (c == '"' || c == '\\') {
                    character('\\');
                    character(static_cast<char>(c));
                } else if (c < 32 || c >= 127) {
                    format("\\u%04x", static_cast<unsigned>(c));
                } else {
                    character(static_cast<char>(c));
                }
            }
        }
        character('"');
    }
    void age(bool valid, uint64_t then_us, uint64_t now_us) {
        if (!valid)
            text("null");
        else if (now_us < then_us)
            text("0");
        else
            format("%llu", static_cast<unsigned long long>((now_us - then_us) / 1000));
    }
    bool finish() {
        flush();
        return ok_;
    }

private:
    void character(char value) {
        if (!ok_) return;
        if (used_ == sizeof(buffer_)) flush();
        if (ok_) buffer_[used_++] = value;
    }
    void flush() {
        if (ok_ && used_) ok_ = send_(context_, buffer_, used_);
        used_ = 0;
    }
    Send   send_;
    void*  context_;
    bool   ok_ = true;
    size_t used_{};
    char   buffer_[512]{};
};

inline const char* door_name(DoorState state) {
    switch (state) {
    case DoorState::Open:
        return "open";
    case DoorState::Closed:
        return "closed";
    case DoorState::Opening:
        return "opening";
    case DoorState::Closing:
        return "closing";
    case DoorState::Stopped:
        return "stopped";
    case DoorState::HalfOpen:
        return "half_open";
    case DoorState::Vent:
        return "vent";
    case DoorState::MovingToHalf:
        return "moving_to_half";
    case DoorState::MovingToVent:
        return "moving_to_vent";
    default:
        return "unknown";
    }
}

inline bool write_report(JsonWriter& out, const SystemInfo& system,
                         const GarageObservation& observation, const CrashInfo& crash,
                         RamLog& logs) {
    const auto  now_us    = system.uptime_us;
    const auto& bus       = observation.garage;
    const auto& counters  = observation.counters;
    const auto& transport = observation.transport;
    const bool  connected = bus_contact_fresh(observation, now_us);
    out.text("{\"schema\":1,\"version\":");
    out.string(system.version);
    out.text(",\"board\":");
    out.string(system.board);
    out.text(",\"elf_sha256\":");
    out.string(system.elf_sha256);
    out.text(",\"reset_reason\":");
    out.string(system.reset_reason);
    out.format(
        ",\"uptime_ms\":%llu,\"heap\":{\"free_internal\":%u,\"minimum_internal\":%u,"
        "\"largest_internal\":%u},\"stack_free_bytes\":{\"hcp\":%u,\"owner\":%u,\"http\":%u},"
        "\"owner_age_ms\":",
        static_cast<unsigned long long>(system.uptime_ms),
        static_cast<unsigned>(system.free_internal), static_cast<unsigned>(system.minimum_internal),
        static_cast<unsigned>(system.largest_internal),
        static_cast<unsigned>(observation.stack_free_bytes),
        static_cast<unsigned>(system.owner_stack_free),
        static_cast<unsigned>(system.http_stack_free));
    if (system.owner_seen)
        out.format("%u", static_cast<unsigned>(system.owner_age_ms));
    else
        out.text("null");
    out.format(",\"hcp\":{\"responder_ready\":%s,\"bus_seen\":%s,\"connected\":%s,"
               "\"enumeration_seen\":%s,\"worker_age_ms\":",
               observation.responder_ready ? "true" : "false", bus.bus_seen ? "true" : "false",
               connected ? "true" : "false", bus.enumeration_seen ? "true" : "false");
    out.age(observation.responder_ready, observation.published_us, now_us);
    out.text(",\"contact_age_ms\":");
    out.age(bus.bus_seen, bus.last_bus_us, now_us);
    out.text(",\"state_age_ms\":");
    out.age(bus.state_valid || bus.last_state_us != 0, bus.last_state_us, now_us);
    out.text(",\"door_state\":");
    out.string(connected && state_fresh(bus, now_us, bus_max_age_us) ? door_name(bus.state)
                                                                     : "unknown");
    out.format(",\"last_broadcast\":{\"fresh\":%s,\"age_ms\":",
               connected && observation_fresh(bus.raw_feedback_valid, bus.last_broadcast_us, now_us,
                                              bus_max_age_us)
                   ? "true"
                   : "false");
    out.age(bus.raw_register_count != 0, bus.last_broadcast_us, now_us);
    out.format(",\"register_count\":%u,\"registers\":[",
               static_cast<unsigned>(bus.raw_register_count));
    for (unsigned i = 0; i < bus.raw_register_count && i < GarageSnapshot::raw_register_capacity;
         ++i)
        out.format("%s%u", i ? "," : "", static_cast<unsigned>(bus.raw_registers[i]));
    out.text("]}");
    out.format(
        ",\"counters\":{\"accepted_requests\":%u,\"broadcasts\":%u,\"scan_polls\":%u,"
        "\"status_polls\":%u,\"empty_polls\":%u,\"replies_generated\":%u,\"exceptions\":%u,"
        "\"malformed_frames\":%u,\"crc_errors\":%u,\"foreign_frames\":%u,\"output_too_small\":%u},",
        static_cast<unsigned>(counters.accepted_requests),
        static_cast<unsigned>(counters.broadcasts), static_cast<unsigned>(counters.scan_polls),
        static_cast<unsigned>(counters.status_polls), static_cast<unsigned>(counters.empty_polls),
        static_cast<unsigned>(counters.replies), static_cast<unsigned>(counters.exceptions),
        static_cast<unsigned>(counters.malformed_frames),
        static_cast<unsigned>(counters.crc_errors), static_cast<unsigned>(counters.foreign_frames),
        static_cast<unsigned>(counters.output_too_small));
    out.format("\"transport\":{\"rx_bytes\":%u,\"rx_overflows\":%u,\"rx_driver_errors\":%u,"
               "\"tx_errors\":%u,\"replies_queued\":%u,\"max_software_turnaround_us\":%llu,",
               static_cast<unsigned>(transport.rx_bytes),
               static_cast<unsigned>(transport.rx_overflows),
               static_cast<unsigned>(transport.rx_driver_errors),
               static_cast<unsigned>(transport.tx_errors), static_cast<unsigned>(transport.replies),
               static_cast<unsigned long long>(transport.max_observed_turnaround_us));
    out.text("\"ulp\":");
    if (!transport.ulp.enabled)
        out.text("null,");
    else {
        const auto& u = transport.ulp;
        out.format(
            "{\"verified_at_boot\":%s,\"cookie\":%u,\"entries\":%u,\"bit_cycles\":%u,"
            "\"rx_max_late_cycles\":%u,\"tx_max_late_cycles\":%u,\"pin_faults\":%u,"
            "\"stack_faults\":%u,\"rx_timing_errors\":%u,\"tx_timing_errors\":%u,"
            "\"control_epoch\":%u,\"control_sequence\":%u,\"inhibited\":%u,"
            "\"max_status_gap_ticks\":%u,",
            u.verified_at_boot ? "true" : "false", static_cast<unsigned>(u.cookie),
            static_cast<unsigned>(u.entries), static_cast<unsigned>(u.bit_cycles),
            static_cast<unsigned>(u.rx_max_late), static_cast<unsigned>(u.tx_max_late),
            static_cast<unsigned>(u.pin_faults), static_cast<unsigned>(u.stack_faults),
            static_cast<unsigned>(u.rx_timing_errors), static_cast<unsigned>(u.tx_timing_errors),
            static_cast<unsigned>(u.control_epoch), static_cast<unsigned>(u.control_sequence),
            static_cast<unsigned>(u.inhibited), static_cast<unsigned>(u.max_status_gap_ticks));
        out.format(
            "\"startup_error\":%u,\"calibration_hz\":%u,\"verify_stage\":%u,\"verify_words\":%u,"
            "\"first_word\":%u,\"peer_first_word\":%u,\"verify_sdk_error\":%d,\"peer_error\":%d,"
            "\"startup_frame_bytes\":%u,\"code_sha\":\"",
            static_cast<unsigned>(u.startup_error), static_cast<unsigned>(u.calibration_hz),
            static_cast<unsigned>(u.verify_stage), static_cast<unsigned>(u.verify_words),
            static_cast<unsigned>(u.first_word), static_cast<unsigned>(u.peer_first_word),
            static_cast<int>(u.verify_sdk_error), static_cast<int>(u.peer_error),
            static_cast<unsigned>(u.startup_frame_bytes));
        for (auto byte : u.code_sha) out.format("%02x", static_cast<unsigned>(byte));
        out.format("\",\"cold_start\":%s,\"code_verify_us\":%u,"
                   "\"arm_published_uptime_us\":%llu,\"attach_ready_uptime_us\":%llu,"
                   "\"first_reply_observed_uptime_us\":%llu,\"report_sampling\":",
                   u.cold_start ? "true" : "false", static_cast<unsigned>(u.code_verify_us),
                   static_cast<unsigned long long>(u.arm_published_uptime_us),
                   static_cast<unsigned long long>(u.attach_ready_uptime_us),
                   static_cast<unsigned long long>(u.first_reply_observed_uptime_us));
        const auto& sampling = u.report_sampling;
        if (!sampling.enabled)
            out.text("null");
        else
            out.format("{\"reads\":%u,\"failures\":%u,\"failure_streak\":%u,\"age_us\":%u}",
                       static_cast<unsigned>(sampling.reads),
                       static_cast<unsigned>(sampling.failures),
                       static_cast<unsigned>(sampling.failure_streak),
                       static_cast<unsigned>(sampling.age_us));
        out.text("},");
    }
    out.format(
        "\"fifo_overflows\":%u,\"buffer_full\":%u,\"parity_errors\":%u,\"frame_errors\":%u,"
        "\"breaks\":%u,\"event_drops\":%u,\"log_drops\":%u,\"expired_intents\":%u,\"last_frame_"
        "bytes\":%u,\"last_frame_header\":\"",
        static_cast<unsigned>(transport.fifo_overflows),
        static_cast<unsigned>(transport.buffer_full),
        static_cast<unsigned>(transport.parity_errors),
        static_cast<unsigned>(transport.frame_errors), static_cast<unsigned>(transport.breaks),
        static_cast<unsigned>(transport.event_drops), static_cast<unsigned>(transport.log_drops),
        static_cast<unsigned>(transport.expired_intents),
        static_cast<unsigned>(transport.last_frame_size));
    for (auto byte : transport.last_frame_header) out.format("%02x", static_cast<unsigned>(byte));
    out.format("\",\"last_transfer\":{\"frame_bytes\":%u,\"truncated\":%s,\"age_ms\":",
               static_cast<unsigned>(transport.last_transfer_size),
               transport.last_transfer_size > 64 ? "true" : "false");
    out.age(transport.last_transfer_size != 0, transport.last_transfer_us, now_us);
    out.text(",\"hex\":\"");
    for (unsigned i = 0; i < transport.last_transfer_size && i < 64; ++i)
        out.format("%02x", static_cast<unsigned>(transport.last_transfer[i]));
    out.format("\"},\"first_error\":{\"kind\":\"%s\",\"frame_bytes\":%u,\"age_ms\":",
               transport.first_error_kind == 2 ? "legacy_startup"
               : transport.first_error_size    ? "crc"
                                               : "none",
               static_cast<unsigned>(transport.first_error_size));
    out.age(transport.first_error_time_valid, transport.first_error_us, now_us);
    out.text(",\"hex\":\"");
    for (unsigned i = 0; i < transport.first_error_size && i < 64; ++i)
        out.format("%02x", static_cast<unsigned>(transport.first_error[i]));
    out.text("\"");
    out.text(",\"timing\":");
    if (transport.first_error_trace_count) {
        out.text("{\"last_start_delta_cycles\":[");
        for (unsigned i = 0; i < transport.first_error_trace_count && i < 31; ++i) {
            if (i) out.text(",");
            out.format("%u", static_cast<unsigned>(transport.first_error_start_deltas[i]));
        }
        out.format("],\"start_delta_quantum_cycles\":%u,\"last_delta_quantum_cycles\":1,\"idle_"
                   "cycles\":%u}",
                   static_cast<unsigned>(transport.first_error_trace_quantum),
                   static_cast<unsigned>(transport.first_error_idle_cycles));
    } else {
        out.text("null");
    }
    out.text("}}},\"crash\":{\"status\":");
    out.string(crash.status);
    out.text(",\"build_match\":");
    out.string(crash.build_match);
    out.format(",\"error\":%d,\"bytes\":%u,\"pc\":%u,\"backtrace_corrupt\":%s,\"task\":",
               crash.error, static_cast<unsigned>(crash.bytes), static_cast<unsigned>(crash.pc),
               crash.backtrace_corrupt ? "true" : "false");
    out.string(crash.task);
    out.text(",\"elf_sha256\":");
    out.string(crash.elf_sha256);
    out.text(",\"backtrace\":[");
    for (size_t i = 0; i < crash.depth && i < 16; ++i)
        out.format("%s%u", i ? "," : "", static_cast<unsigned>(crash.backtrace[i]));
    LogWindow  window{};
    const bool available = logs.window(window);
    out.format("]},\"log\":{\"available\":%s,\"capacity\":%u,\"dropped\":%u,\"entries\":[",
               available ? "true" : "false", static_cast<unsigned>(RamLog::capacity),
               static_cast<unsigned>(window.dropped));
    bool first = true;
    if (available && window.first) {
        for (auto sequence = window.first; sequence <= window.last; ++sequence) {
            LogEntry entry{};
            if (!logs.read(sequence, entry)) continue; // overwritten/contended while streaming
            out.format("%s{\"sequence\":%llu,\"uptime_ms\":%llu,\"text\":", first ? "" : ",",
                       static_cast<unsigned long long>(entry.sequence),
                       static_cast<unsigned long long>(entry.uptime_ms));
            out.string(entry.text);
            out.text("}");
            first = false;
        }
    }
    out.text("]},\"monitoring\":");
#if defined(ESP_PLATFORM) || defined(SUPRAMATIC_MONITOR_RUNTIME_TEST)
    monitoring::report(out);
#else
    out.text("null");
#endif
    out.text("}");
    return out.finish();
}
} // namespace supramatic::diagnostics
