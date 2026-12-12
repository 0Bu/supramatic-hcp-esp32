// SPDX-License-Identifier: MIT
#include "logic/diagnostic_report.hpp"
#include "logic/homekit_mapping.hpp"
#include "logic/status_led.hpp"
#include "logic/hcp_trace_log.hpp"
#include "logic/hcp_uap1.hpp"
#include <algorithm>
#include <cassert>
#include <string>
#include <thread>
#include <vector>

using namespace supramatic;
using namespace supramatic::diagnostics;
int main() {
    {
        HcpTraceLog       trace;
        GarageObservation o{};
        o.transport.ulp.cookie          = 7;
        o.transport.ulp.report_sampling = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, true};
        std::vector<std::string> lines;
        auto                     sink = [&](const char* line) { lines.emplace_back(line); };
        trace.poll(false, o, 0, "test", nullptr, sink);
        assert(lines.empty());
        trace.poll(true, o, 0, "test", nullptr, sink);
        unsigned reports = 0;
        for (const auto& line : lines)
            if (line.find("HCP_DIAG_REPORT") == 0) {
                ++reports;
                assert(line.find("reads=4294967295 failures=4294967295 streak=4294967295 "
                                 "age_us=4294967295") != std::string::npos);
                assert(line.size() < 256);
            }
        assert(reports == 1);
        const auto before = lines.size();
        trace.poll(true, o, 1000, "test", nullptr, sink);
        assert(lines.size() == before);
        o.transport.ulp.report_sampling.reset(false);
        trace.poll(true, o, 60000, "test", nullptr, sink);
        assert(lines.size() == before + 3); // Regular summary, without sampler diagnostics.
    }
    {
        // Independent HCP1 reference vectors verify only the checksum arithmetic.
        const uint8_t scan[]      = {0x28, 0x82, 0x01, 0x80, 0x06};
        const uint8_t broadcast[] = {0x00, 0x92, 0x12, 0x02, 0x35};
        assert(startup_crc8_candidate(scan, sizeof(scan) - 1) == 0x06);
        assert(startup_crc8_candidate(broadcast, sizeof(broadcast) - 1) == 0x35);
        assert(startup_crc8_candidate(scan, sizeof(scan)) == 0);
        const uint8_t captured[] = {2,  '0', '2', '0', '0', 'B', '0', '1', 'E', 3,
                                    10, 1,   1,   1,   1,   1,   1,   1,   1};
        const auto    evidence   = inspect_startup_ascii(captured, sizeof(captured));
        assert(evidence.decoded && evidence.size == 4 && evidence.suffix_size == 9);
        assert(evidence.bytes[0] == 2 && evidence.bytes[1] == 0 && evidence.bytes[2] == 0xb0);
        assert(evidence.checksum_match && evidence.calculated == 0x1e && evidence.received == 0x1e);
        assert(evidence.hcp1_expected_size == 3 && !evidence.hcp1_length_match);
        assert(evidence.suffix_lf == 1 && evidence.suffix_soh == evidence.suffix_size - 1 &&
               !evidence.suffix_other);
        const uint8_t hcp1_scan_ascii[] = {2, '2', '8', '8', '2', '0', '1', '8', '0', '0', '6', 3};
        const auto    hcp1_shape = inspect_startup_ascii(hcp1_scan_ascii, sizeof(hcp1_scan_ascii));
        assert(hcp1_shape.decoded && hcp1_shape.checksum_match && hcp1_shape.hcp1_length_match &&
               hcp1_shape.hcp1_expected_size == 5 && !hcp1_shape.suffix_size);
        uint8_t corrupted[sizeof(captured)];
        std::memcpy(corrupted, captured, sizeof(captured));
        corrupted[8]         = 'F';
        const auto wrong_crc = inspect_startup_ascii(corrupted, sizeof(corrupted));
        assert(wrong_crc.decoded && !wrong_crc.checksum_match && wrong_crc.received == 0x1f);
        corrupted[8] = 'e';
        assert(inspect_startup_ascii(corrupted, sizeof(corrupted)).checksum_match);
        corrupted[8] = 'G';
        assert(!inspect_startup_ascii(corrupted, sizeof(corrupted)).decoded);
        assert(!inspect_startup_ascii(nullptr, sizeof(captured)).decoded);
        assert(!inspect_startup_ascii(captured, 1).decoded);
        assert(!inspect_startup_ascii(captured, 9).decoded); // Missing ETX.
        const uint8_t odd[] = {2, '0', '2', '0', '0', '0', 3};
        assert(!inspect_startup_ascii(odd, sizeof(odd)).decoded);
        uint8_t maximum[65];
        std::memset(maximum, '0', sizeof(maximum));
        maximum[0]  = 2;
        maximum[63] = 3;
        assert(inspect_startup_ascii(maximum, 64).size == 31);
        assert(!inspect_startup_ascii(maximum, 65).decoded);
        maximum[63] = '0';
        assert(!inspect_startup_ascii(maximum, 64).decoded);
    }
    {
        HcpTraceLog       trace;
        GarageObservation o{};
        o.transport.ulp.cookie       = 7;
        o.transport.first_error_kind = 2;
        o.transport.first_error_size = 20;
        const uint8_t probe[]        = {2,  '0', '2', '0', '0', 'B', '0', '1', 'E', 3,
                                        10, 1,   1,   1,   1,   1,   1,   1,   1,   2};
        std::memcpy(o.transport.first_error, probe, sizeof(probe));
        std::vector<std::string> lines;
        auto                     sink = [&](const char* line) { lines.emplace_back(line); };
        trace.poll(false, o, 0, "test", nullptr, sink);
        assert(lines.empty());
        trace.poll(true, o, 0, "test", nullptr, sink);
        assert(lines[2].find("HCP_RX_STARTUP_RAW") == 0);
        assert(lines[2].find("hex=023032303042303145030a010101010101010102") != std::string::npos);
        assert(lines[3].find("verified=0 crc=not_applicable") != std::string::npos);
        assert(lines[4].find("HCP_RX_STARTUP_HEX") == 0);
        assert(lines[4].find("body=0200b01e crc8_poly07_initf3_match=1") != std::string::npos);
        assert(lines[4].find("suffix_bytes=10 protocol_verified=0") != std::string::npos);
        assert(lines[5].find("HCP_RX_ENVELOPE_SHAPE") == 0);
        assert(lines[5].find("context=startup body_bytes=4 hcp1_expected=3 hcp1_length_match=0") !=
               std::string::npos);
        assert(lines[5].find("suffix_soh=8 suffix_lf=1 suffix_other=1 protocol_verified=0") !=
               std::string::npos);
        for (const auto& line : lines) assert(line.size() < 256);
        for (const auto& line : lines) {
            assert(line.find("HCP_RX_ERROR") == std::string::npos);
            assert(line.find("HCP_RX_CRC") == std::string::npos);
        }
        const auto before = lines.size();
        trace.poll(true, o, 1, "test", nullptr, sink);
        assert(lines.size() == before);
        o.transport.first_error_kind = 1;
        o.counters.crc_errors        = 1;
        trace.poll(true, o, 2, "test", nullptr, sink);
        assert(lines[before].find("HCP_RX_ERROR") == 0);
        assert(lines[before + 1].find("HCP_RX_CRC") == 0);
        assert(lines[before + 2].find("context=crc body_bytes=4 hcp1_expected=3") !=
               std::string::npos);
        assert(o.counters.crc_errors == 1); // Morphology must not hide a post-RTU CRC fault.
        const auto after = lines.size();
        trace.poll(true, o, 3, "test", nullptr, sink);
        assert(lines.size() == after);
    }
    {
        HcpTraceLog       trace;
        GarageObservation o{};
        o.transport.ulp.cookie                = 7;
        o.transport.ulp.entries               = 1;
        o.transport.first_error_size          = 20;
        o.transport.first_error_trace_count   = 19;
        o.transport.first_error_trace_quantum = 256;
        for (auto& value : o.transport.first_error_start_deltas) value = 65535;
        o.counters.crc_errors = 1;
        std::vector<std::string> lines;
        auto                     sink = [&](const char* line) {
            assert(std::strlen(line) <= 255);
            assert(std::string(line) != "HCP_DIAG format_limit");
            lines.emplace_back(line);
        };
        uint8_t elf[32]{};
        trace.poll(false, o, 0, "test", elf, sink);
        assert(lines.empty());
        trace.poll(true, o, 0, "test", elf, sink);
        assert(lines.size() == 10);
        assert(lines[2].find("retained=1") != std::string::npos);
        assert(lines[4].find("65535,65535,65535,65535,65535,65535,65535,65535") !=
               std::string::npos);
        assert(lines[4].find("quantum=256 last_quantum=1") != std::string::npos);
        trace.poll(true, o, 1, "test", elf, sink);
        assert(lines.size() == 10);
        o.counters.crc_errors = 2;
        trace.poll(true, o, 10, "test", elf, sink);
        assert(lines.size() == 10);
        trace.poll(true, o, 1000, "test", elf, sink);
        assert(lines.size() == 13 && lines[10].find("crc=2") != std::string::npos);
        trace.poll(false, o, 61000, "test", elf, sink);
        assert(lines.size() == 13);
        trace.poll(true, o, 61000, "test", elf, sink);
        assert(lines.size() == 23 && lines[13].find("HCP_DIAG_BEGIN") == 0);
        o.transport.ulp.cookie = 9;
        trace.poll(true, o, 61001, "test", elf, sink);
        assert(lines.size() == 33 && lines[23].find("cookie=9") != std::string::npos);
        o.transport.ulp.startup_frame_bytes = 10;
        trace.poll(true, o, 61002, "test", elf, sink);
        assert(lines.size() == 34 &&
               lines.back().find("integrity=unverified") != std::string::npos);
        o.garage.raw_feedback_valid = true;
        o.garage.raw_register_count = 9;
        o.garage.last_broadcast_us  = 62000000;
        trace.poll(true, o, 62000, "test", elf, sink);
        assert(lines.size() == 35 && lines.back().find("HCP_FEEDBACK_RAW") == 0);
        o.garage.raw_registers[0]  = 123;
        o.garage.last_broadcast_us = 63000000;
        trace.poll(true, o, 63000, "test", elf, sink);
        assert(lines.size() == 35); // Rolling counter alone does not flood the log.
        o.garage.raw_registers[5] = 0xbeef;
        trace.poll(true, o, 63001, "test", elf, sink);
        assert(lines.size() == 36 && lines.back().find("beef") != std::string::npos);
    }
    {
        // A mailbox publication in the current millisecond must not become "future"
        // merely because the log's display timestamp is rounded down.
        HcpTraceLog       trace;
        GarageObservation o{};
        o.responder_ready = o.garage.bus_seen = true;
        o.published_us = o.garage.last_bus_us = 1000999;
        bool fresh                            = false;
        auto sink                             = [&](const char* line) {
            if (std::strstr(line, "fresh=1")) fresh = true;
        };
        trace.poll(true, o, 1000, "test", nullptr, sink, 1000999);
        assert(fresh);
        HcpTraceLog future;
        fresh          = false;
        o.published_us = 1001000;
        future.poll(true, o, 1000, "test", nullptr, sink, 1000999);
        assert(!fresh); // Actual future/corrupt samples remain invalid.
    }
    RamLog    log;
    LogWindow window{};
    assert(log.window(window) && window.first == 0 && window.last == 0);
    LogEntry entry{};
    assert(!log.read(0, entry));
    for (unsigned i = 1; i <= 40; ++i) log.append("safe project message\r\n", i);
    assert(log.window(window) && window.first == 9 && window.last == 40);
    assert(!log.read(1, entry) && log.read(9, entry));
    assert(entry.uptime_ms == 9 && std::string(entry.text) == "safe project message");
    for (const auto* secret :
         {"PASSWORD=secret", "token=secret", "x-HM://secret", "Private Key: secret"}) {
        log.append(secret, 41);
        assert(log.window(window) && log.read(window.last, entry));
        assert(std::string(entry.text) == "[redacted]");
    }
    log.append(std::string(1000, 'a'), 42);
    assert(log.window(window) && log.read(window.last, entry));
    assert(std::strlen(entry.text) == 255 && std::string(entry.text).substr(252) == "...");
    log.append("concurrent", 0);
    std::thread producer([&] {
        for (unsigned i = 0; i < 10000; ++i) log.append("concurrent", i);
    });
    for (unsigned i = 0; i < 10000; ++i) {
        if (log.window(window) && window.last && log.read(window.last, entry))
            assert(entry.sequence == window.last && std::string(entry.text) == "concurrent");
    }
    producer.join();

    GarageObservation observation{};
    observation.responder_ready    = true;
    observation.published_us       = 1'000'000;
    observation.garage.bus_seen    = true;
    observation.garage.last_bus_us = 1'000'000;
    assert(bus_contact_fresh(observation, 1'500'000));
    assert(!bus_contact_fresh(observation, 1'500'001)); // worker died despite recent bus contact
    observation.published_us = 3'000'000;
    assert(bus_contact_fresh(observation, 3'000'000));
    observation.published_us++;
    assert(!bus_contact_fresh(observation, 3'000'001)); // no later bus traffic
    assert(!bus_contact_fresh(observation, 999'999));   // clock regression
    assert(homekit::garage_values(observation, 3'000'001).current.reason ==
           homekit::UnavailableReason::BusStale);
    led::Inputs led;
    led.started = led.wifi_configured = led.wifi_connected = led.hap_ready = led.paired = true;
    led.bus_seen = bus_contact_fresh(observation, 3'000'001);
    assert(led::phase(led) == led::Phase::BusDown);
    SystemInfo system{};
    system.uptime_ms = 60'000;
    system.uptime_us = 60'000'000;
    system.version   = "quoted\"version\\\n";
    CrashInfo crash{};
    RamLog    escaped;
    escaped.append("<script>\"\\\n\t", 17);
    std::string json;
    JsonWriter  writer(
        [](void* context, const char* data, size_t bytes) {
            static_cast<std::string*>(context)->append(data, bytes);
            return true;
        },
        &json);
    assert(write_report(writer, system, observation, crash, escaped));
    assert(json.find("quoted\\\"version\\\\\\u000a") != std::string::npos);
    assert(json.find("\"connected\":false") != std::string::npos);
    assert(json.find("\"door_state\":\"unknown\"") != std::string::npos);
    assert(json.find("\"first_error\":{\"kind\":\"none\"") != std::string::npos);
    constexpr auto m          = UINT32_MAX;
    observation.transport.ulp = {true, true, m, m, m, m, m, m, m, m, m, m, m, m, m, m, m};
    observation.transport.ulp.cold_start                     = true;
    observation.transport.ulp.code_verify_us                 = m;
    observation.transport.ulp.arm_published_uptime_us        = UINT64_MAX;
    observation.transport.ulp.attach_ready_uptime_us         = UINT64_MAX;
    observation.transport.ulp.first_reply_observed_uptime_us = UINT64_MAX;
    observation.transport.first_error_size                   = 20;
    observation.transport.first_error_trace_count            = 1;
    observation.transport.first_error_start_deltas[0]        = 65535;
    observation.transport.first_error_idle_cycles            = m;
    json.clear();
    JsonWriter ulp_writer(
        [](void* context, const char* data, size_t bytes) {
            static_cast<std::string*>(context)->append(data, bytes);
            return true;
        },
        &json);
    assert(write_report(ulp_writer, system, observation, crash, escaped));
    assert(json.find("\"report_sampling\":null") != std::string::npos);
    assert(json.find("\"first_error\":{\"kind\":\"crc\"") != std::string::npos);
    assert(json.find("\"max_status_gap_ticks\":4294967295") != std::string::npos);
    assert(json.find("\"cold_start\":true,\"code_verify_us\":4294967295") != std::string::npos);
    assert(json.find("\"arm_published_uptime_us\":18446744073709551615") != std::string::npos);
    assert(json.find("\"first_reply_observed_uptime_us\":18446744073709551615") !=
           std::string::npos);
    assert(json.find("\"timing\":{\"last_start_delta_cycles\":[65535],"
                     "\"start_delta_quantum_cycles\":1,\"last_delta_quantum_cycles\":1,"
                     "\"idle_cycles\":4294967295}") != std::string::npos);
    observation.transport.first_error_kind    = 2;
    observation.transport.ulp.report_sampling = {m, m, m, m, true};
    json.clear();
    assert(write_report(ulp_writer, system, observation, crash, escaped));
    assert(json.find("\"report_sampling\":{\"reads\":4294967295,\"failures\":4294967295,"
                     "\"failure_streak\":4294967295,\"age_us\":4294967295}") != std::string::npos);
    assert(json.find("\"first_error\":{\"kind\":\"legacy_startup\"") != std::string::npos);
    unsigned   sends{};
    JsonWriter failed(
        [](void* context, const char*, size_t) {
            ++*static_cast<unsigned*>(context);
            return false;
        },
        &sends);
    assert(!write_report(failed, system, observation, crash, escaped) && sends == 1);
    {
        // Short broadcasts and unknown states on a live bus must bypass the 1 s RAW throttle
        // and emit bounded HCP_FEEDBACK_ANOMALY lines, while partial disconnected fixtures stay
        // quiet.
        HcpTraceLog       trace;
        GarageObservation o{};
        o.transport.ulp.cookie        = 7;
        o.garage.bus_seen             = true;
        o.garage.state_valid          = true;
        o.garage.position_valid       = true;
        o.garage.light_valid          = true;
        o.garage.actuator_error_valid = true;
        o.garage.raw_feedback_valid   = true;
        o.garage.raw_register_count   = 9;
        o.garage.state                = DoorState::Closing;
        o.garage.raw_state            = 0x0260;
        o.garage.raw_registers[1]     = 0x0000;
        o.garage.raw_registers[2]     = 0x0260;
        o.garage.last_broadcast_us    = 1'000'000;
        std::vector<std::string> lines;
        auto                     sink = [&](const char* line) { lines.emplace_back(line); };
        trace.poll(true, o, 1000, "test", nullptr, sink);
        assert(std::none_of(lines.begin(), lines.end(), [](const std::string& s) {
            return s.find("HCP_FEEDBACK_ANOMALY") != std::string::npos;
        }));
        // Unknown state within the 1 s RAW throttle window emits HCP_FEEDBACK_ANOMALY immediately.
        o.garage.state             = DoorState::Unknown;
        o.garage.state_valid       = false;
        o.garage.raw_state         = 0x1234;
        o.garage.raw_registers[2]  = 0x1234;
        o.garage.last_broadcast_us = 1'100'000;
        trace.poll(true, o, 1100, "test", nullptr, sink);
        assert(!lines.empty() && lines.back().find("HCP_FEEDBACK_ANOMALY") == 0);
        assert(lines.back().find("count=9 valid=0111 raw_state=1234") != std::string::npos);
        const auto after_unknown = lines.size();
        // Repeated identical anomaly within 1 s is rate-limited.
        trace.poll(true, o, 1400, "test", nullptr, sink);
        assert(lines.size() == after_unknown);
        // Distinct short broadcast (>= 250 ms later) emits immediately with count=3.
        o.garage.raw_register_count   = 3;
        o.garage.light_valid          = false;
        o.garage.actuator_error_valid = false;
        o.garage.raw_registers[2]     = 0x0160;
        o.garage.raw_state            = 0x0160;
        o.garage.state                = DoorState::Opening;
        o.garage.state_valid          = true;
        o.garage.last_broadcast_us    = 1'400'000;
        trace.poll(true, o, 1400, "test", nullptr, sink);
        assert(lines.size() == after_unknown + 1);
        assert(lines.back().find("HCP_FEEDBACK_ANOMALY") == 0 &&
               lines.back().find("count=3 valid=1100 raw_state=0160") != std::string::npos);
    }
    {
        // Feed CRC-checked broadcasts through both diagnostic paths, including the Modbus limit.
        hcp::ContinuousResponder decoder;
        GarageObservation        o{};
        HcpTraceLog              trace;
        FeedbackDropTracker      tracker;
        std::vector<std::string> feedback;
        uint64_t                 now_ms{};
        auto                     broadcast = [&](uint8_t quantity, uint16_t state = 0x4000) {
            uint8_t frame[hcp::RTU_MAX_ADU]{0, hcp::WRITE_MULTIPLE_REGISTERS};
            hcp::put_u16(frame + 2, hcp::BROADCAST_REGISTER);
            hcp::put_u16(frame + 4, quantity);
            frame[6] = 2 * quantity;
            for (unsigned i = 0; i < quantity; ++i)
                hcp::put_u16(frame + 7 + 2 * i, i == 2 ? state : i);
            const auto size = hcp::append_crc(frame, 7 + frame[6], sizeof(frame));
            const auto broadcasts = decoder.counters().broadcasts;
            now_ms += 500;
            decoder.process(frame, size, nullptr, 0, now_ms * 1000);
            assert(decoder.counters().broadcasts == broadcasts + 1);
            o.garage = decoder.snapshot();
            feedback.clear();
            trace.poll(true, o, now_ms, "test", nullptr, [&](const char* line) {
                if (std::strncmp(line, "HCP_FEEDBACK_", 13) == 0) feedback.emplace_back(line);
            });
        };
        auto drop = [&]() {
            FeedbackDropEvent event{};
            char              line[128]{};
            if (tracker.observe(o.garage, true, event))
                print_feedback_drop(event.raw_state, event.packed,
                                    [&](const char* format, auto... args) {
                                        std::snprintf(line, sizeof(line), format, args...);
                                    });
            return std::string(line);
        };
        assert(drop().empty()); // Unarmed until the first normal broadcast.
        broadcast(9);
        assert(drop().empty() && feedback.size() == 1 && feedback[0].find("HCP_FEEDBACK_RAW") == 0);
        broadcast(2);
        assert(o.garage.raw_state == 0x4000 && o.garage.raw_registers[2] == 0);
        assert(drop() ==
               "HCP_FEEDBACK_DROP reg1=0001 reg2=na count=2 valid=1100 bus=1 healthy=1\n");
        assert(feedback.size() == 1 && feedback[0].find("HCP_FEEDBACK_ANOMALY") == 0 &&
               feedback[0].find("count=2 valid=1100 raw_state=na pos=1") != std::string::npos);
        assert(drop().empty()); // A second observation of the same drop stays quiet.
        broadcast(1);
        assert(drop().find("reg1=na reg2=na count=1") != std::string::npos);
        assert(feedback.size() == 1 &&
               feedback[0].find("raw_state=na pos=255") != std::string::npos);
        broadcast(9);
        assert(drop().empty()); // Recovery re-arms the tracker.
        for (const uint16_t closing_seq : {uint16_t{0x0260}, uint16_t{0x4260}, uint16_t{0x4060}}) {
            broadcast(9, closing_seq);
            assert(drop().empty());
            assert(std::none_of(feedback.begin(), feedback.end(), [](const std::string& line) {
                return line.find("HCP_FEEDBACK_DROP") != std::string::npos ||
                       line.find("HCP_FEEDBACK_ANOMALY") != std::string::npos;
            }));
        }
        broadcast(9, 0x7760);
        assert(drop().find("reg1=0001 reg2=7760 count=9 valid=0111") != std::string::npos);
        broadcast(9, 0x7761);
        assert(drop().find("reg1=0001 reg2=7761 count=9 valid=0111") != std::string::npos);
        for (const uint8_t quantity : {10, 27, 123}) {
            broadcast(quantity);
            const auto count = "count=" + std::to_string(quantity) + " valid=1111";
            assert(drop().find("reg1=0001 reg2=4000 " + count) != std::string::npos);
            assert(feedback.size() == 1 && feedback[0].find("HCP_FEEDBACK_ANOMALY") == 0 &&
                   feedback[0].find(count + " raw_state=4000 pos=1") != std::string::npos);
        }
        json.clear();
        assert(write_report(writer, system, o, crash, escaped));
        assert(json.find("\"register_count\":123,\"registers\":[0,1,16384,3,4,5,6,7,8]") !=
               std::string::npos);
    }
    std::puts("Diagnostics: bounded/redacted concurrent log, JSON escaping, stale bus and stream "
              "failure passed");
}
