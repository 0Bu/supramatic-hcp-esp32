// SPDX-License-Identifier: AGPL-3.0-only
#include "hcp_bus.hpp"
#include <cstring>

namespace supramatic {
void HcpBus::rx_error(uint64_t now_us) {
    responder_.invalidate_feedback();
    used_       = 0;
    discard_    = true;
    receiving_  = true;
    last_rx_us_ = now_us;
    ++diagnostics_.rx_driver_errors;
}

void HcpBus::append(const uint8_t* data, size_t bytes, uint64_t now_us) {
    receiving_  = true;
    last_rx_us_ = now_us;
    diagnostics_.rx_bytes += static_cast<uint32_t>(bytes);
    if (discard_) return;
    if (bytes > sizeof(rx_) - used_) {
        used_    = 0;
        discard_ = true;
        responder_.invalidate_feedback();
        ++diagnostics_.rx_overflows;
        return;
    }
    std::memcpy(rx_ + used_, data, bytes);
    used_ += bytes;
}
void HcpBus::receive_event(size_t bytes, bool frame_end, uint64_t now_us) {
    // A lost event or corrupted size cannot become an unbounded drain of later frames.
    if (bytes > 1024) {
        rx_error(now_us);
        return;
    }
    while (bytes) {
        const auto want  = bytes < sizeof(chunk_) ? bytes : sizeof(chunk_);
        const int  count = uart_read_bytes(port_, chunk_, want, 0);
        if (count <= 0 || static_cast<size_t>(count) > want) {
            rx_error(now_us);
            return;
        }
        append(chunk_, static_cast<size_t>(count), now_us);
        bytes -= static_cast<size_t>(count);
    }
    if (frame_end) finish_frame(now_us);
}

void HcpBus::poll(uint64_t now_us) {
    // Bound work even if a noisy bus never becomes idle.
    for (unsigned reads = 0; reads < 8; ++reads) {
        const int count = uart_read_bytes(port_, chunk_, sizeof(chunk_), 0);
        if (count < 0) {
            rx_error(now_us);
            return;
        }
        if (count == 0) break;
        if (static_cast<size_t>(count) > sizeof(chunk_)) {
            rx_error(now_us);
            return;
        }
        append(chunk_, static_cast<size_t>(count), now_us);
    }
    if (!receiving_ || now_us < last_rx_us_ || now_us - last_rx_us_ < frame_gap_us) return;

    finish_frame(now_us);
}

void HcpBus::finish_frame(uint64_t now_us) {
    if (!discard_ && used_ != 0) {
        diagnostics_.last_frame_size = static_cast<uint16_t>(used_);
        std::memset(diagnostics_.last_frame_header, 0, sizeof(diagnostics_.last_frame_header));
        std::memcpy(diagnostics_.last_frame_header, rx_,
                    used_ < sizeof(diagnostics_.last_frame_header)
                        ? used_
                        : sizeof(diagnostics_.last_frame_header));
        // Preserve unsolicited payload transfers for error/identity research without inventing
        // their meaning or changing acknowledgements. Serial/firmware/error subtypes differ.
        const bool transfer =
            used_ >= 15 && rx_[0] == hcp::ACCESSORY_ADDRESS &&
            ((rx_[1] == 0x17 && hcp::get_u16(rx_ + 2) == hcp::STATE_REGISTER &&
              hcp::get_u16(rx_ + 6) == hcp::COMMAND_REGISTER && rx_[12] == 0x04) ||
             (rx_[1] == 0x10 && hcp::get_u16(rx_ + 2) == hcp::COMMAND_REGISTER && rx_[8] == 0x04));
        if (transfer && hcp::crc_valid(rx_, used_)) {
            diagnostics_.last_transfer_size = static_cast<uint16_t>(used_);
            diagnostics_.last_transfer_us   = now_us;
            std::memset(diagnostics_.last_transfer, 0, sizeof(diagnostics_.last_transfer));
            std::memcpy(diagnostics_.last_transfer, rx_,
                        used_ < sizeof(diagnostics_.last_transfer)
                            ? used_
                            : sizeof(diagnostics_.last_transfer));
        }
        const size_t reply = responder_.process(rx_, used_, tx_, sizeof(tx_), now_us);
        if (reply != 0) {
            const int written = uart_write_bytes(port_, tx_, reply);
            if (written < 0 || static_cast<size_t>(written) != reply) {
                ++diagnostics_.tx_errors;
                responder_.invalidate_feedback();
            } else {
                ++diagnostics_.replies;
            }
            const uint64_t observed = now_us - last_rx_us_;
            if (observed > diagnostics_.max_observed_turnaround_us)
                diagnostics_.max_observed_turnaround_us = observed;
        }
    }
    used_      = 0;
    receiving_ = false;
    discard_   = false;
}
} // namespace supramatic
