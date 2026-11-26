// SPDX-License-Identifier: AGPL-3.0-only
// Experimental RTC-domain owner. No scheduler, flash, NVS, networking or action intents.
#include "../shared/probe.h"
#include "../shared/neutral.h"
#include "ulp_riscv.h"
#include "ulp_riscv_gpio.h"
#include "ulp_riscv_utils.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/rtc_io_reg.h"

volatile poc_shared             shared;
static poc_report               report;
static poc_gap_tracker          status_gap;
static uint8_t                  rx[256], tx[21];
static uint32_t                 rx_starts[POC_TRACE_STARTS];
static uint32_t                 bit_cycles, timing_limit, previous_cycles, previous_rtc;
static volatile uint32_t* const stack_canary = (volatile uint32_t*)(POC_RESERVE_BYTES - 768);

static inline uint32_t cycles(void) { return (uint32_t)ULP_RISCV_GET_CCOUNT(); }
static inline uint32_t rtc_ticks(void) {
    REG_SET_BIT(RTC_CNTL_TIME_UPDATE_REG, RTC_CNTL_TIME_UPDATE);
    return REG_READ(RTC_CNTL_TIME0_REG);
}
static inline unsigned input(void) {
    return (REG_GET_FIELD(RTC_GPIO_IN_REG, RTC_GPIO_IN_NEXT) >> POC_RX_GPIO) & 1U;
}
static inline void output(unsigned high) {
    // The SDK register-conversion macro does not parenthesize its argument.
    // Pass a single value rather than a conditional expression through it.
    const uint32_t port = high ? RTC_GPIO_OUT_W1TS_REG : RTC_GPIO_OUT_W1TC_REG;
    REG_WRITE(port, 1UL << (POC_TX_GPIO + RTC_GPIO_OUT_DATA_W1TS_S));
}
static void publish(void) {
    ++shared.report.sequence;
    // RTC stores are ordered on this core; prevent compiler reordering. The
    // tested S3 ULP traps on the standard RISC-V FENCE instruction.
    __asm__ volatile("" ::: "memory");
    const uint32_t*    src = (const uint32_t*)&report;
    volatile uint32_t* dst = (volatile uint32_t*)&shared.report;
    for (unsigned i = 1; i < sizeof(report) / 4; ++i) dst[i] = src[i];
    __asm__ volatile("" ::: "memory");
    ++shared.report.sequence;
}
static void heartbeat(unsigned poll_kind) {
    const uint32_t now = cycles(), ticks = rtc_ticks();
    if (report.samples && !report.hcp_enabled) {
        const uint32_t cg = now - previous_cycles, tg = ticks - previous_rtc;
        if (cg > report.max_cycle_gap) report.max_cycle_gap = cg;
        if (tg > report.max_rtc_gap) report.max_rtc_gap = tg;
    }
    if (report.hcp_enabled) poc_observe_gap(&report, &status_gap, ticks, poll_kind);
    previous_cycles  = now;
    previous_rtc     = ticks;
    report.cycles    = now;
    report.rtc_ticks = ticks;
    ++report.samples;
    if (*stack_canary != 0xfeedb00cU) ++report.stack_faults;
    if (!(REG_READ(RTC_IO_TOUCH_PAD5_REG) & RTC_IO_TOUCH_PAD5_MUX_SEL) ||
        !(REG_READ(RTC_IO_TOUCH_PAD6_REG) & RTC_IO_TOUCH_PAD6_MUX_SEL) ||
        !(REG_GET_FIELD(RTC_GPIO_ENABLE_REG, RTC_GPIO_ENABLE) & (1U << POC_TX_GPIO)))
        ++report.pin_faults;
    publish();
}
static inline uint32_t wait_at(uint32_t target) {
    uint32_t now;
    do {
        now = cycles();
    } while ((int32_t)(now - target) < 0);
    return now - target;
}
// Prepare operands before waiting. No function call, division or diagnostic
// memory traffic belongs between the deadline and the actual GPIO access.
// The post-I/O timestamp bounds software lateness, not the external waveform.
static inline __attribute__((always_inline)) uint32_t tx_edge(uint32_t target, unsigned high) {
    const uint32_t port =
        high ? RISCV_REG_CONV(RTC_GPIO_OUT_W1TS_REG) : RISCV_REG_CONV(RTC_GPIO_OUT_W1TC_REG);
    const uint32_t mask = 1UL << (POC_TX_GPIO + RTC_GPIO_OUT_DATA_W1TS_S);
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
    return (value >> (RTC_GPIO_IN_NEXT_S + POC_RX_GPIO)) & 1U;
}
static int receive_byte(uint32_t start, uint8_t* value, uint16_t* crc) {
    const uint32_t period = bit_cycles, limit = timing_limit;
    uint32_t       at = start + period / 2, late;
    if (sample_at(at, &late)) {
        poc_record_timing(&report, 0, late, late > limit);
        if (late > limit) shared.rx_diag |= POC_RX_TIMING;
        ++report.framing_errors;
        shared.rx_diag |= POC_RX_FRAMING;
        return 0;
    }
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
    // Use the parity-bit interval for incremental CRC instead of a frame-end scan.
    const uint16_t next_crc = poc_crc_step(*crc, byte);
    at += period;
    uint32_t       l;
    const unsigned received_parity = sample_at(at, &l);
    if (l > late) late = l;
    at += period;
    const unsigned stop = sample_at(at, &l);
    if (l > late) late = l;
    poc_record_timing(&report, 0, late, late > limit);
    if (late > limit) shared.rx_diag |= POC_RX_TIMING;
    if (received_parity != parity) {
        ++report.parity_errors;
        shared.rx_diag |= POC_RX_PARITY;
        return 0;
    }
    if (!stop) {
        ++report.framing_errors;
        shared.rx_diag |= POC_RX_FRAMING;
        return 0;
    }
    if (late > limit) return 0;
    *crc   = next_crc;
    *value = byte;
    return 1;
}
static int transmit(unsigned count) {
    const uint32_t period = bit_cycles, limit = timing_limit;
    uint32_t       at = cycles() + period, maximum = 0, violations = 0;
    for (unsigned n = 0; n < count; ++n) {
        uint16_t symbol = poc_tx_symbol(tx[n]);
        for (unsigned phase = 0; phase < 11; ++phase) {
            const uint32_t late = tx_edge(at, symbol & 1U);
            if (late > maximum) maximum = late;
            violations += late > limit;
            symbol >>= 1U;
            at += period;
        }
    }
    wait_at(at); // Keep the final stop symbol high; this is not another edge.
    poc_record_timing(&report, 1, maximum, violations);
    if (violations) shared.rx_diag |= POC_RX_TIMING;
    return violations == 0;
}
int main(void) {
    // SDK ULP startup does not clear BSS: a restarted coprocessor increments this receipt.
    report = shared.report;
    ++report.entries;
    *stack_canary = 0xfeedb00cU;
    report.magic  = POC_MAGIC;
    report.cookie = shared.cookie;
    ulp_riscv_gpio_init(POC_RX_GPIO);
    ulp_riscv_gpio_input_enable(POC_RX_GPIO);
    ulp_riscv_gpio_init(POC_TX_GPIO);
    output(1);
    ulp_riscv_gpio_set_output_mode(POC_TX_GPIO, RTCIO_MODE_OUTPUT);
    ulp_riscv_gpio_output_enable(POC_TX_GPIO);
    ulp_riscv_gpio_pulldown_disable(POC_TX_GPIO);
    unsigned used = 0, discard = 0;
    uint16_t frame_crc = 0xffff;
    uint32_t last_end = 0, next_heartbeat = cycles();
    heartbeat(POC_POLL_NONE);
    for (;;) {
        const uint32_t now = cycles();
        if (!report.hcp_enabled && shared.arm_token == (report.cookie ^ POC_ARM) &&
            shared.bit_cycles >= 200 && shared.bit_cycles <= 500 &&
            shared.gap_cycles > shared.bit_cycles * 11) {
            bit_cycles         = shared.bit_cycles;
            timing_limit       = bit_cycles / 3;
            report.hcp_enabled = 1;
            publish();
        }
        if (report.hcp_enabled && !input()) {
            uint8_t   byte;
            const int ok = receive_byte(now, &byte, &frame_crc);
            last_end     = now + 11 * bit_cycles;
            if (!ok)
                discard = 1;
            else {
                ++report.rx_bytes;
                if (used < sizeof(rx) && !discard) {
                    if (used < POC_TRACE_STARTS) rx_starts[used] = now;
                    rx[used++] = byte;
                } else if (!discard) {
                    discard = 1;
                    ++report.overflows;
                    shared.rx_diag |= POC_RX_OVERFLOW;
                }
            }
            continue; // No RTC sampling/publication in the inter-character timing budget.
        }
        if (report.hcp_enabled && (used || discard)) {
            if ((int32_t)(now - last_end) < (int32_t)shared.gap_cycles) continue;
            shared.rx_diag |= POC_RX_FRAME;
            if (!discard) {
                ++report.frames;
                report.last_frame_bytes = used;
                const int count =
                    poc_classify(rx, used, tx, sizeof(tx), frame_crc,
                                 report.rtu_started || report.startup_frames || report.frames != 1);
                if (used >= 4 && frame_crc == 0 && (rx[1] == 0x10 || rx[1] == 0x17))
                    report.rtu_started = 1;
                if (count == -5) {
                    ++report.startup_frames;
                    poc_capture_rx(&shared.first_startup_rx, rx_starts, used, report.frames,
                                   report.rtu_started, bit_cycles, shared.gap_cycles, now);
                    poc_capture_trace(&shared.first_startup, rx, used, frame_crc);
                } else if (count == -1) {
                    ++report.crc_errors;
                    shared.rx_diag |= POC_RX_CRC;
                    poc_capture_rx(&shared.first_crc_rx, rx_starts, used, report.frames,
                                   report.rtu_started, bit_cycles, shared.gap_cycles, now);
                    poc_capture_crc(&shared.first_crc, rx, used, frame_crc);
                } else if (count == -3)
                    ++report.foreign_frames;
                else if (count == -4)
                    ++report.unsupported_frames;
                else if (count < 0) {
                    ++report.malformed;
                    shared.rx_diag |= POC_RX_MALFORMED;
                } else if (count == 0)
                    ++report.broadcasts;
                else {
                    ++report.polls;
                    const uint32_t errors = report.timing_errors;
                    const int replied = transmit((unsigned)count) && report.timing_errors == errors;
                    if (replied) ++report.replies;
                    // Publication fits the protected RTU idle interval after our own reply.
                    heartbeat(replied ? poc_poll_kind(rx) : POC_POLL_NONE);
                }
            }
            used = discard = 0;
            frame_crc      = 0xffff;
            next_heartbeat = cycles() + 8750;
        }
        if (!report.hcp_enabled && (int32_t)(now - next_heartbeat) >= 0) {
            heartbeat(POC_POLL_NONE);
            next_heartbeat = cycles() + 8750;
        }
    }
}
