// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include "driver/uart.h"
#include "logic/hcp_uap1.hpp"

namespace supramatic {

// The production UART/clock shell is also compiled against the host fake UART.
// Caller is the sole owner. Snapshot reads across tasks are handled outside it.
class HcpBus {
public:
    static constexpr uint64_t frame_gap_us = 1750;
    explicit HcpBus(uart_port_t port) : port_(port) {}
    // The production event path reads exactly the driver event's bytes. A hardware timeout
    // configured longer than the RTU gap closes that frame, even after a delayed task wakeup.
    void receive_event(size_t bytes, bool frame_end, uint64_t now_us);
    void poll(uint64_t now_us); // legacy host clock shell; production uses receive_event

    bool submit(DoorCommand command, uint64_t now_us, uint64_t expires = 0) {
        return responder_.submit(command, now_us, expires);
    }
    void cancel_commands() { responder_.cancel_commands(); }
    void cancel_motion() { responder_.cancel_motion(); }
    void cancel_light() { responder_.cancel_light(); }
    void request_pause(uint64_t now_us, uint32_t generation) {
        responder_.request_pause(now_us, generation);
    }
    void                    end_pause() { responder_.end_pause(); }
    void                    poll_pause(uint64_t now_us) { responder_.poll_pause(now_us); }
    const hcp::PauseReport& pause() const { return responder_.pause(); }
    void                    rx_error(uint64_t now_us);
    const GarageSnapshot&   snapshot() const { return responder_.snapshot(); }
    uint64_t                raw_broadcast_us() const { return snapshot().last_broadcast_us; }
    const hcp::Counters&    counters() const { return responder_.counters(); }
    const BusDiagnostics&   diagnostics() const { return diagnostics_; }
    // Action word inserted into the last processed frame; diagnostics only.
    uint32_t expired_intents() const { return responder_.expired_intents(); }
    uint16_t last_action() const { return responder_.last_action(); }
    uint16_t take_last_action() { return responder_.take_last_action(); }

private:
    void           finish_frame(uint64_t now_us);
    void           append(const uint8_t* data, size_t bytes, uint64_t now_us);
    uart_port_t    port_;
    hcp::Responder responder_{};
    uint8_t        rx_[hcp::RTU_MAX_ADU]{};
    uint8_t        tx_[hcp::MAX_REPLY_BYTES]{};
    uint8_t        chunk_[64]{};
    size_t         used_{};
    uint64_t       last_rx_us_{};
    bool           receiving_{};
    bool           discard_{};
    BusDiagnostics diagnostics_{};
};
} // namespace supramatic
