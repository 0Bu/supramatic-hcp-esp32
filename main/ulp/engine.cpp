// SPDX-License-Identifier: AGPL-3.0-only
// RTC-only HCP owner. The same bounded domain responder is used by host and UART builds.
#include "mailbox.hpp"
#include "startup.hpp"
#include "rx_trace.hpp"
#include "ulp_riscv.h"
#include "ulp_riscv_gpio.h"
#include "ulp_riscv_utils.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/rtc_io_reg.h"
#include <cstring>
using namespace supramatic;
namespace wire = supramatic::ulp;
// Small byte-copy fallback for compiler-generated POD copies, outside bit timing.
extern "C" __attribute__((noinline, optimize("no-tree-loop-distribute-patterns"))) void*
memcpy(void* destination, const void* source, size_t count) {
    auto*       to   = static_cast<unsigned char*>(destination);
    const auto* from = static_cast<const unsigned char*>(source);
    for (size_t i = 0; i < count; ++i) to[i] = from[i];
    return destination;
}
extern "C" __attribute__((noinline, optimize("no-tree-loop-distribute-patterns"))) void*
memset(void* destination, int value, size_t count) {
    auto* to = static_cast<unsigned char*>(destination);
    for (size_t i = 0; i < count; ++i) to[i] = static_cast<unsigned char>(value);
    return destination;
}
extern "C" {
volatile wire::Shared shared;
extern const uint16_t layout[] __attribute__((used)) = {wire::schema,
                                                        sizeof(wire::Shared),
                                                        sizeof(wire::Control),
                                                        sizeof(wire::Report),
                                                        offsetof(wire::Shared, control),
                                                        offsetof(wire::Shared, report),
                                                        sizeof(GarageSnapshot),
                                                        sizeof(hcp::Counters),
                                                        sizeof(wire::State),
                                                        sizeof(wire::Intent),
                                                        offsetof(wire::Control, intents),
                                                        offsetof(wire::Report, responder),
                                                        sizeof(hcp::ContinuousResponder),
                                                        offsetof(wire::State, rtc_ticks),
                                                        offsetof(GarageSnapshot, last_bus_us),
                                                        offsetof(GarageSnapshot, last_state_us),
                                                        hcp::ContinuousResponder::snapshot_offset(),
                                                        hcp::ContinuousResponder::counters_offset(),
                                                        offsetof(wire::Control, trace_enabled)};
}
namespace {
hcp::ContinuousResponder& responder =
    const_cast<hcp::ContinuousResponder&>(shared.report.responder);
wire::State& state = const_cast<wire::State&>(shared.report.state);
// Known HCP polls, nine-register broadcasts and pause transfers fit in 31 bytes.
// Larger ADUs are drained and rejected, never truncated into an accepted frame.
uint8_t                  rx[64], tx[21];
uint32_t                 bit_cycles, timing_limit, cancel_all, cancel_light, clock_ratio;
uint64_t                 origin_ticks;
volatile uint32_t* const stack_canary =
    reinterpret_cast<volatile uint32_t*>(wire::reserve_bytes - wire::stack_bytes);
uint32_t cycles() { return ULP_RISCV_GET_CCOUNT(); }
uint64_t ticks() {
    REG_SET_BIT(RTC_CNTL_TIME_UPDATE_REG, RTC_CNTL_TIME_UPDATE);
    uint32_t high, low;
    do {
        high = REG_READ(RTC_CNTL_TIME1_REG);
        low  = REG_READ(RTC_CNTL_TIME0_REG);
    } while (high != REG_READ(RTC_CNTL_TIME1_REG));
    return (static_cast<uint64_t>(high & 0xffffU) << 32U) | low;
}
unsigned input() {
    return (REG_GET_FIELD(RTC_GPIO_IN_REG, RTC_GPIO_IN_NEXT) >> wire::rx_gpio) & 1U;
}
void output(unsigned high) {
    const uint32_t port = high ? RTC_GPIO_OUT_W1TS_REG : RTC_GPIO_OUT_W1TC_REG;
    REG_WRITE(port, 1UL << (wire::tx_gpio + RTC_GPIO_OUT_DATA_W1TS_S));
}
void forensic(unsigned used, uint64_t now, bool bad);
void begin_update() {
    const auto sequence = shared.report.sequence; // LP is the sole writer.
    if (!(sequence & 1U)) shared.report.sequence = sequence + 1U;
    __asm__ volatile("" ::: "memory");
}
void end_update() {
    __asm__ volatile("" ::: "memory");
    const auto sequence = shared.report.sequence;
    if (sequence & 1U) shared.report.sequence = sequence + 1U;
}
void publish(unsigned size = 0, uint64_t now = 0, unsigned reply = 0, bool bad = false) {
    begin_update();
    __asm__ volatile("" ::: "memory");
    state.cycles    = cycles();
    state.rtc_ticks = ticks();
    state.now_us    = wire::fixed_ticks_to_us(state.rtc_ticks - origin_ticks, clock_ratio);
    if (*stack_canary != 0xfeedb00cU) ++state.stack_faults;
    if (!(REG_READ(RTC_IO_TOUCH_PAD5_REG) & RTC_IO_TOUCH_PAD5_MUX_SEL) ||
        !(REG_READ(RTC_IO_TOUCH_PAD6_REG) & RTC_IO_TOUCH_PAD6_MUX_SEL) ||
        !(REG_GET_FIELD(RTC_GPIO_ENABLE_REG, RTC_GPIO_ENABLE) & (1U << wire::tx_gpio)))
        ++state.pin_faults;
    if (reply == 15) {
        state.runtime_flags &= ~2U;
        state.max_status_gap_ticks = 0;
    } else if (reply == 21 && rx[12] == 3 && rx[9] <= 2) {
        const auto     low = static_cast<uint32_t>(state.rtc_ticks);
        const uint32_t gap = low - state.last_status_ticks;
        if ((state.runtime_flags & 2U) && gap > state.max_status_gap_ticks)
            state.max_status_gap_ticks = gap;
        state.last_status_ticks = low;
        state.runtime_flags |= 2U;
    }
    state.expired_intents = responder.expired_intents();
    if (size) forensic(size, now, bad);
    __asm__ volatile("" ::: "memory");
    ++shared.report.sequence;
}
bool read_control(wire::Control& control) {
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        const uint32_t seq = shared.control.sequence;
        if (seq & 1U) continue;
        __asm__ volatile("" ::: "memory");
        auto* dst = reinterpret_cast<uint32_t*>(&control);
        auto* src = reinterpret_cast<volatile uint32_t*>(&shared.control);
        for (unsigned i = 0; i < sizeof(control) / 4; ++i) dst[i] = src[i];
        __asm__ volatile("" ::: "memory");
        if (shared.control.sequence == seq && !(seq & 1U)) return true;
    }
    responder.cancel_commands();
    state.inhibited = 1;
    return false;
}
void commands(uint64_t stamp, uint64_t now) {
    wire::Control control;
    if (!read_control(control)) return;
    if (control.cancel_all != cancel_all) {
        responder.cancel_commands();
        cancel_all = control.cancel_all;
    }
    if (control.cancel_light != cancel_light) {
        responder.cancel_light();
        cancel_light = control.cancel_light;
    }
    (void)wire::consume(control, state, responder, stamp, now, shared.tick_hz, clock_ratio);
}
void timing(unsigned tx_direction, uint32_t late, uint32_t violations) {
    auto& maximum = tx_direction ? state.tx_max_late : state.rx_max_late;
    if (late > maximum) maximum = late;
    if (tx_direction)
        state.tx_timing_errors += violations;
    else
        state.rx_timing_errors += violations;
}
static inline uint32_t wait_at(uint32_t target) {
    uint32_t now;
    do {
        now = cycles();
    } while (static_cast<int32_t>(now - target) < 0);
    return now - target;
}
static inline uint16_t tx_symbol(uint8_t byte) {
    unsigned parity = byte ^ (byte >> 4U);
    parity ^= parity >> 2U;
    parity ^= parity >> 1U;
    return (uint16_t)((byte << 1U) | ((parity & 1U) << 9U) | (1U << 10U));
}

static inline __attribute__((always_inline)) uint32_t tx_edge(uint32_t target, unsigned high) {
    const uint32_t port =
        high ? RISCV_REG_CONV(RTC_GPIO_OUT_W1TS_REG) : RISCV_REG_CONV(RTC_GPIO_OUT_W1TC_REG);
    const uint32_t mask = 1UL << (wire::tx_gpio + RTC_GPIO_OUT_DATA_W1TS_S);
    uint32_t       now, late;
    __asm__ volatile(".option push\n.option norvc\n"
                     "poc_tx_io_begin_%=:\n"
                     "1: rdcycle %[now]\n"
                     "sub %[late], %[now], %[target]\n"
                     "bltz %[late], 1b\n"
                     "sw %[mask], 0(%[port])\n"
                     "rdcycle %[now]\n"
                     "sub %[late], %[now], %[target]\n"
                     "poc_tx_io_end_%=:\n.option pop\n"
                     : [now] "=&r"(now), [late] "=&r"(late)
                     : [target] "r"(target), [port] "r"(port), [mask] "r"(mask)
                     : "memory");
    return late;
}
static inline __attribute__((always_inline)) unsigned sample_at(uint32_t target, uint32_t* late) {
    const uint32_t port = RISCV_REG_CONV(RTC_GPIO_IN_REG);
    uint32_t       now, delta, value;
    __asm__ volatile(".option push\n.option norvc\n"
                     "poc_rx_io_begin_%=:\n"
                     "1: rdcycle %[now]\n"
                     "sub %[delta], %[now], %[target]\n"
                     "bltz %[delta], 1b\n"
                     "lw %[value], 0(%[port])\n"
                     "rdcycle %[now]\n"
                     "sub %[delta], %[now], %[target]\n"
                     "poc_rx_io_end_%=:\n.option pop\n"
                     : [now] "=&r"(now), [delta] "=&r"(delta), [value] "=&r"(value)
                     : [target] "r"(target), [port] "r"(port)
                     : "memory");
    *late = delta;
    return (value >> (RTC_GPIO_IN_NEXT_S + wire::rx_gpio)) & 1U;
}
static int receive_byte(uint32_t start, uint8_t* value, bool trace, unsigned used, uint32_t delta) {
    const uint32_t period = bit_cycles, limit = timing_limit;
    uint32_t       at        = start + period / 2, late;
    const auto     start_bit = sample_at(at, &late);
    begin_update();
    if (start_bit) {
        timing(0, late, wire::timing_violation(late, limit));
        ++state.framing_errors;
        return 0;
    }
    // The start center is already sampled; the first data center is one full
    // bit away. Keep optional RTC writes out of the shorter initial half-bit.
    if (trace) wire::trace_short_store(rx, used, delta);
    uint8_t  byte   = 0;
    unsigned parity = 0;
    for (unsigned i = 0; i < 8; ++i) {
        at += period;
        uint32_t       l;
        const unsigned b = sample_at(at, &l);
        if (l > late) late = l;
        byte |= (uint8_t)(b << i);
        parity ^= b;
    }
    at += period;
    uint32_t       l;
    const unsigned received_parity = sample_at(at, &l);
    if (l > late) late = l;
    at += period;
    const unsigned stop = sample_at(at, &l);
    if (l > late) late = l;
    timing(0, late, wire::timing_violation(late, limit));
    if (received_parity != parity) {
        ++state.parity_errors;
        return 0;
    }
    if (!stop) {
        ++state.framing_errors;
        return 0;
    }
    if (wire::timing_violation(late, limit)) return 0;
    *value = byte;
    return 1;
}
static int transmit(unsigned count) {
    const uint32_t period = bit_cycles, limit = timing_limit;
    uint32_t       at = cycles() + period, maximum = 0, violations = 0;
    for (unsigned n = 0; n < count; ++n) {
        uint16_t symbol = tx_symbol(tx[n]);
        for (unsigned phase = 0; phase < 11; ++phase) {
            const uint32_t late = tx_edge(at, symbol & 1U);
            if (late > maximum) maximum = late;
            violations += wire::timing_violation(late, limit);
            symbol >>= 1U;
            at += period;
        }
    }
    wait_at(at); // Keep the final stop symbol high; this is not another edge.
    timing(1, maximum, violations);
    return violations == 0;
}
void forensic(unsigned used, uint64_t now, bool bad) {
    shared.report.frame_size = used;
    for (unsigned i = 0; i < 8; ++i) shared.report.frame_header[i] = i < used ? rx[i] : 0;
    const bool transfer = used >= 15 && rx[0] == 2 && rx[1] == 0x17 && rx[12] == 4;
    if (!bad && (!transfer || (state.runtime_flags & wire::capture_frozen))) return;
    if (bad) state.runtime_flags |= wire::capture_frozen;
    shared.report.transfer_size = used;
    shared.report.transfer_us   = now;
    // Preserve the RX tail as well; readers expose only the valid raw prefix
    // and explicitly marked timing. This keeps the existing capture allocation.
    for (unsigned i = 0; i < sizeof(rx); ++i) shared.report.transfer[i] = rx[i];
}

__attribute__((noinline)) void process_frame(unsigned used, uint32_t idle, uint32_t last_delta,
                                             bool trace) {
    const bool     startup = wire::quarantine_startup(rx, used, state.runtime_flags);
    const uint64_t stamp   = ticks();
    const uint64_t when    = wire::fixed_ticks_to_us(stamp - origin_ticks, clock_ratio);
    if (startup) {
        state.runtime_flags |= 1U;
        shared.report.startup_bytes = (shared.report.startup_bytes & 0xffff0000U) | used;
        responder.invalidate_feedback();
    } else {
        commands(stamp, when);
        if (state.entries != 1 || state.pin_faults || state.stack_faults ||
            state.rx_timing_errors || state.tx_timing_errors) {
            responder.cancel_commands();
            state.inhibited = 1;
        }
        // The common responder validates every complete request and owns pacing,
        // feedback, intent expiry and matching-poll insertion. No HP response path.
        const unsigned count = responder.process(rx, used, tx, sizeof(tx), when);
        if (responder.counters().accepted_requests) state.runtime_flags |= wire::rtu_started;
        if (count) {
            const auto action = responder.take_last_action();
            if (action) {
                state.last_action = action;
                ++state.action_sequence;
            }
            const bool sent = transmit(count);
            if (sent)
                ++state.replies;
            else
                responder.invalidate_feedback();
            // The RTU idle interval after our reply bounds mailbox publication.
            publish(used, when, sent ? count : 0);
            return;
        }
    }
    if ((startup || responder.counters().crc_errors) &&
        wire::capture_needed(state.runtime_flags, startup, trace)) {
        // A true RTU CRC failure supersedes an optional bootstrap capture. Clear
        // old timing even if Syslog was disabled between the two captures.
        state.runtime_flags &= ~(wire::capture_startup | 256U | 0xffff0000U);
        if (startup) state.runtime_flags |= wire::capture_startup;
        shared.report.startup_bytes &= 0xffffU;
        if (trace) {
            state.runtime_flags |= 256U | (wire::trace_bound16(idle) << 16U);
            shared.report.startup_bytes |= wire::trace_bound16(last_delta) << 16U;
        }
        publish(used, when, 0, true);
    }
}
} // namespace
extern "C" int main() {
    begin_update();
    ++state.entries;
    state.magic   = wire::magic;
    state.schema  = wire::schema;
    state.cookie  = shared.cookie;
    *stack_canary = 0xfeedb00cU;
    ulp_riscv_gpio_init(static_cast<gpio_num_t>(wire::rx_gpio));
    ulp_riscv_gpio_input_enable(static_cast<gpio_num_t>(wire::rx_gpio));
    ulp_riscv_gpio_init(static_cast<gpio_num_t>(wire::tx_gpio));
    output(1);
    ulp_riscv_gpio_set_output_mode(static_cast<gpio_num_t>(wire::tx_gpio), RTCIO_MODE_OUTPUT);
    ulp_riscv_gpio_output_enable(static_cast<gpio_num_t>(wire::tx_gpio));
    ulp_riscv_gpio_pulldown_disable(static_cast<gpio_num_t>(wire::tx_gpio));
    while (shared.tick_hz < 100000 || shared.tick_hz > 200000) {}
    clock_ratio   = shared.tick_ratio;
    origin_ticks  = ticks();
    unsigned used = 0, discard = 0;
    uint32_t last_end = 0, next_heartbeat = cycles();
    uint32_t last_delta = 0;
    bool     trace      = false;
    // Calibration publication ends before the armed wire loop starts.
    while (shared.arm != (state.cookie ^ wire::magic) || shared.bit_cycles < 200 ||
           shared.bit_cycles > 500 || shared.gap_cycles <= shared.bit_cycles * 11) {
        const uint32_t now = cycles();
        if (static_cast<int32_t>(now - next_heartbeat) >= 0) {
            publish();
            next_heartbeat = cycles() + 8750;
        }
    }
    bit_cycles                   = shared.bit_cycles;
    timing_limit                 = bit_cycles / 3;
    const uint32_t symbol_cycles = 11 * bit_cycles;
    begin_update();
    state.bit_cycles = bit_cycles;
    end_update();
    for (;;) {
        const uint32_t now = cycles();
        if (!input()) {
            if (!used) trace = shared.control.trace_enabled != 0;
            if (trace && used) last_delta = wire::trace_start_delta(now, last_end, symbol_cycles);
            uint8_t    byte;
            const bool ok = receive_byte(now, &byte, trace, used, last_delta);
            last_end      = now + symbol_cycles;
            if (!ok) {
                discard = 1;
                responder.invalidate_feedback();
            } else {
                ++state.rx_bytes;
                if (used < sizeof(rx) && !discard) {
                    rx[used++] = byte;
                } else if (!discard) {
                    discard = 1;
                    ++state.overflows;
                    responder.invalidate_feedback();
                }
            }
            continue;
        }
        if (used || discard) {
            if (static_cast<int32_t>(now - last_end) < static_cast<int32_t>(shared.gap_cycles))
                continue;
            if (!discard) {
                process_frame(used, now - last_end, last_delta, trace);
            }
            used = discard = 0;
            end_update();
        }
    }
}
