#pragma once
// Minimal HCP2 accessory responder: enumeration, status polling, and broadcast decoding.
// HCP2 wire register blocks, status/pause framing, and scan constants follow the
// documented HCP2 protocol and MIT-licensed RaHehl/esphome-hcpbridge hcp2_codec.{cpp,h},
// f26138c, with upstream credit to Gifford47/HCPBridgeMqtt. See docs/REUSE.md.
// Motion intents are consumed only by matching 8-register status polls.
// Five-register scan replies carry identity constants, never movement.
// process() receives ONE complete, RTU-silence-delimited ADU from its sole transport
// owner. Fragment assembly, parity handling, timing and thread safety are runtime
// responsibilities. Neither enumeration nor a poll proves fresh door feedback.
#include "garage_state.hpp"
#include "garage_commands.hpp"
#include "hcp_rtu.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>

namespace supramatic::hcp {

inline constexpr uint16_t    COMMAND_REGISTER   = 0x9C41;
inline constexpr uint16_t    STATE_REGISTER     = 0x9CB9;
inline constexpr uint16_t    BROADCAST_REGISTER = 0x9D31;
inline constexpr std::size_t MAX_REPLY_BYTES    = 21; // address, fc, count, 8 registers, CRC

template <bool PauseSupport = true> class ResponderT {
public:
    // Numeric offsets bind the cross-core read-only snapshot ABI at build time.
    static constexpr std::size_t snapshot_offset() { return offsetof(ResponderT, snapshot_); }
    static constexpr std::size_t counters_offset() { return offsetof(ResponderT, counters_); }
    const GarageSnapshot&        snapshot() const noexcept { return snapshot_; }
    const Counters&              counters() const noexcept { return counters_; }
    // Action word inserted into the last processed frame, 0 when none was. Diagnostics only.
    uint32_t expired_intents() const { return commands_.expired(); }
    uint16_t last_action() const noexcept { return last_action_; }
    // Read-and-clear for the bus worker: without this, the worker logs the same word on every
    // loop iteration until the next frame arrives (1 ms cadence) and floods the bounded log ring.
    uint16_t take_last_action() noexcept {
        const uint16_t word = last_action_;
        last_action_        = 0;
        return word;
    }

    bool submit(DoorCommand command, uint64_t now_us, uint64_t expires = 0) {
        if (paused()) return false;
        return commands_.submit(command, snapshot_, now_us, expires);
    }
    void request_pause(uint64_t now_us, uint32_t generation = 0) noexcept {
        if constexpr (PauseSupport) {
            commands_.cancel();
            last_action_        = 0;
            pause_              = {};
            pause_.active       = true;
            pause_.generation   = generation;
            pause_.requested_us = now_us;
        }
    }
    void end_pause() noexcept {
        if constexpr (PauseSupport) pause_.active = false;
    }
    const PauseReport& pause() const noexcept {
        if constexpr (PauseSupport)
            return pause_;
        else {
            static constexpr PauseReport empty{};
            return empty;
        }
    }
    void poll_pause(uint64_t now_us) noexcept {
        if constexpr (PauseSupport) {
            if (pause_.active && !pause_.confirmed &&
                (now_us < pause_.requested_us ||
                 now_us - pause_.requested_us >= pause_ack_timeout_us))
                pause_.timed_out = true;
        }
    }
    void cancel_commands() { commands_.cancel(); }
    void cancel_motion() { commands_.cancel_motion(); }
    void cancel_light() { commands_.cancel_light(); }
    // Runtime transport loss invalidates observations, never creates a motor or
    // obstruction error. Only fresh broadcasts can restore individual fields.
    __attribute__((noinline)) void invalidate_feedback() noexcept {
        if constexpr (PauseSupport) {
            if (pause_.active) {
                pause_.transport_fault = true;
                pause_.confirmed       = false;
            }
        }
        commands_.cancel();
        last_action_                   = 0;
        snapshot_.state_valid          = false;
        snapshot_.position_valid       = false;
        snapshot_.light_valid          = false;
        snapshot_.actuator_error_valid = false;
        snapshot_.actuator_error       = false; // Re-arm fault detection after transport loss.
        snapshot_.obstruction_valid    = false;
        snapshot_.raw_feedback_valid   = false;
    }

    // Input and output may alias. Validation and output-capacity admission happen
    // before any operational state changes or output write. Invalid requests may
    // increment diagnostic counters, but never change the GarageSnapshot.
    std::size_t process(const uint8_t* frame, std::size_t size, uint8_t* out, std::size_t capacity,
                        uint64_t now_us) noexcept {
        last_action_ = 0;
        if (frame == nullptr || size < 4 || size > RTU_MAX_ADU) {
            increment(counters_.malformed_frames);
            return 0;
        }
        if (!crc_valid(frame, size)) {
            increment(counters_.crc_errors);
            return 0;
        }
        const uint8_t address  = frame[0];
        const uint8_t function = frame[1];
        if (address != ACCESSORY_ADDRESS && address != BROADCAST_ADDRESS) {
            increment(counters_.foreign_frames);
            return 0;
        }
        if (address == BROADCAST_ADDRESS) return process_broadcast(frame, size, now_us);
        // An exception/response is not a request. In particular, a reflected
        // exception must not start a response loop on an echoing transceiver.
        if ((function & 0x80U) != 0) return malformed();
        // This personality consumes 0x10 ONLY as broadcast feedback, without
        // acknowledgement. An addressed 0x10 is outside its supported profile;
        // do not acknowledge or execute it either.
        if (function == WRITE_MULTIPLE_REGISTERS) return malformed();
        if (function != READ_WRITE_REGISTERS) return exception(function, 0x01, out, capacity);

        // 0x17 ADU = addr,fc,read_start(2),read_qty(2),write_start(2),
        // write_qty(2),byte_count,write_data,crc(2).
        if (size < 15) return malformed();
        const uint16_t read_start     = get_u16(frame + 2);
        const uint16_t read_quantity  = get_u16(frame + 4);
        const uint16_t write_start    = get_u16(frame + 6);
        const uint16_t write_quantity = get_u16(frame + 8);
        const uint8_t  byte_count     = frame[10];
        if (read_quantity == 0 || read_quantity > 125 || write_quantity == 0 ||
            write_quantity > 121 || static_cast<unsigned>(byte_count) != 2U * write_quantity ||
            size != 13U + byte_count || !register_range_valid(read_start, read_quantity) ||
            !register_range_valid(write_start, write_quantity))
            return malformed();
        if (read_start != STATE_REGISTER || write_start != COMMAND_REGISTER)
            return exception(function, 0x02, out, capacity);
        // Deliberately bounded policy: only the three known HCP blocks are
        // implemented. Unknown valid lengths get an exception, never a fabricated
        // all-zero extension. This differs from upstream's compatibility fallback.
        if (read_quantity != 2 && read_quantity != 5 && read_quantity != 8)
            return exception(function, 0x03, out, capacity);
        const std::size_t reply_size = 5U + 2U * read_quantity;
        if (out == nullptr || capacity < reply_size) {
            increment(counters_.output_too_small);
            return 0;
        }

        // Consume all input before emitting, supporting an in-place response.
        const uint16_t request_word = get_u16(frame + 11);
        const uint16_t counter      = request_word & 0xFF00U;
        const uint16_t command      = static_cast<uint16_t>((request_word & 0x00FFU) << 8U);
        // Copy the transfer payload before writing out: input/output may alias.
        const bool pause_transfer = (request_word & 0xFFU) == 0x04 && write_quantity >= 3 &&
                                    write_quantity <= 9 && frame[13] == 0x19;
        // The drive also transfers its lamp indication as 0x04/0x1700 or
        // 0x04/0x1701. Acknowledge only the captured two-register shape; this
        // transfer is not fresh lamp feedback and never actuates anything.
        const bool lamp_transfer = read_quantity == 2 && write_quantity == 2 &&
                                   (request_word & 0xFFU) == 0x04 && frame[13] == 0x17 &&
                                   frame[14] <= 1;
        const bool     transfer_ack = pause_transfer || lamp_transfer;
        const uint16_t named =
            pause_transfer ? static_cast<uint16_t>((frame[14] << 8U) | frame[15]) : 0;
        poll_pause(now_us);
        out[0] = ACCESSORY_ADDRESS;
        out[1] = READ_WRITE_REGISTERS;
        out[2] = static_cast<uint8_t>(2U * read_quantity);
        for (std::size_t i = 0; i < read_quantity; ++i) put_u16(out + 3 + 2 * i, 0);
        // Build once: transfer ACKs use no empty-poll bit or identity payload.
        put_u16(out + 3, transfer_ack         ? static_cast<uint16_t>(counter & 0x7F00U)
                         : read_quantity == 2 ? static_cast<uint16_t>(counter | 0x0004U)
                                              : counter);
        put_u16(out + 5, transfer_ack
                             ? 0x04FD
                             : static_cast<uint16_t>(command | (read_quantity == 8   ? 1U
                                                                : read_quantity == 5 ? 5U
                                                                                     : 0U)));
        if (read_quantity == 5 && !transfer_ack) {
            put_u16(out + 7, 0x0430);
            put_u16(out + 9, 0x10FF);
            put_u16(out + 11, 0xA845);
        }
        bool announced_pause = false;
        if constexpr (PauseSupport) {
            if (read_quantity == 8 && write_quantity == 2 && (request_word & 0xFFU) == 0x03 &&
                pause_.active && !pause_.timed_out && !pause_.transport_fault) {
                announced_pause = true;
                put_u16(out + 5, static_cast<uint16_t>(command | 0x0029U));
                put_u16(out + 7, ACCESSORY_ADDRESS);
                pause_.announced    = true;
                pause_.announced_us = now_us;
                increment(pause_.announcements);
            }
        }
        // Only 0x04/0x19 can be a pause receipt; a lamp transfer never is.
        if constexpr (PauseSupport) {
            if (pause_transfer) {
                pause_.named_address = named;
                if (pause_.active && pause_.announced && !pause_.timed_out &&
                    !pause_.transport_fault && now_us >= pause_.announced_us &&
                    named == ACCESSORY_ADDRESS) {
                    pause_.confirmed    = true;
                    pause_.confirmed_us = now_us;
                    increment(pause_.acknowledgements);
                } else {
                    increment(pause_.rejected_acknowledgements);
                }
            }
        }
        const bool status_poll =
            read_quantity == 8 && write_quantity <= 2 && (request_word & 0xFFU) == 0x03;
        if (!announced_pause && status_poll && !paused()) {
            const auto cmd = commands_.take(snapshot_, now_us);
            last_action_   = cmd.reg2;
            put_u16(out + 7, cmd.reg2);
            put_u16(out + 9, cmd.reg3);
        }
        append_crc(out, reply_size - 2, capacity);

        snapshot_.bus_seen    = true;
        snapshot_.last_bus_us = now_us;
        increment(counters_.accepted_requests);
        increment(counters_.replies);
        if (read_quantity == 5) {
            snapshot_.enumeration_seen = true;
            increment(counters_.scan_polls);
        } else if (status_poll) {
            increment(counters_.status_polls);
        } else {
            increment(counters_.empty_polls);
        }
        return reply_size;
    }

private:
    // Share bounded counter updates instead of duplicating them in the small ULP image.
    __attribute__((noinline)) static void increment(uint32_t& counter) noexcept {
        if (counter != std::numeric_limits<uint32_t>::max()) ++counter;
    }

    std::size_t malformed() noexcept {
        increment(counters_.malformed_frames);
        return 0;
    }

    std::size_t exception(uint8_t function, uint8_t code, uint8_t* out,
                          std::size_t capacity) noexcept {
        if (out == nullptr || capacity < 5) {
            increment(counters_.output_too_small);
            return 0;
        }
        out[0] = ACCESSORY_ADDRESS;
        out[1] = static_cast<uint8_t>(function | 0x80U);
        out[2] = code;
        append_crc(out, 3, capacity);
        increment(counters_.exceptions);
        increment(counters_.replies);
        return 5;
    }

    std::size_t process_broadcast(const uint8_t* frame, std::size_t size,
                                  uint64_t now_us) noexcept {
        if (frame[1] != WRITE_MULTIPLE_REGISTERS) return malformed();
        if (size < 11) return malformed();
        const uint16_t first      = get_u16(frame + 2);
        const uint16_t quantity   = get_u16(frame + 4);
        const uint8_t  byte_count = frame[6];
        if (quantity == 0 || quantity > 123 || static_cast<unsigned>(byte_count) != 2U * quantity ||
            size != 9U + byte_count || !register_range_valid(first, quantity))
            return malformed();
        if (first != BROADCAST_REGISTER) {
            increment(counters_.foreign_frames);
            return 0;
        }

        // Commit one completely validated broadcast. A generic motor error is
        // retained as such; it is not a proven obstruction sensor.
        GarageSnapshot next     = snapshot_;
        next.raw_register_count = static_cast<uint8_t>(quantity);
        for (unsigned i = 0; i < GarageSnapshot::raw_register_capacity; ++i)
            next.raw_registers[i] = i < quantity ? get_u16(frame + 7 + 2 * i) : 0;
        next.raw_feedback_valid = true;
        next.last_broadcast_us  = now_us;
        next.bus_seen           = true;
        next.last_bus_us        = now_us;
        bool has_feedback       = false;
        if (quantity > 2) {
            next.raw_state   = get_u16(frame + 7 + 2 * 2);
            next.state       = decode_door_state(next.raw_state);
            next.state_valid = next.state != DoorState::Unknown;
            if (next.state_valid) {
                next.last_state_us = now_us;
                has_feedback       = true;
            }
        }
        if (quantity > 1) {
            // Broadcast register 1 packs the drive target position in the high byte
            // and the current door position (0..200) in the low byte (e.g. 0xC830).
            const uint8_t position = static_cast<uint8_t>(get_u16(frame + 7 + 2) & 0xFFU);
            next.position_valid    = position <= 200;
            if (next.position_valid) {
                next.position_200     = position;
                next.last_position_us = now_us;
                has_feedback          = true;
            }
        }
        next.light_valid          = quantity > 6;
        next.actuator_error_valid = quantity > 6;
        if (next.light_valid) {
            const uint16_t flags = get_u16(frame + 7 + 2 * 6);
            next.light_on        = (flags & 0x0010U) != 0;
            next.actuator_error  = (flags & 0x3000U) != 0;
            // A shorter broadcast omits this register without clearing its last reported bit.
            if (next.actuator_error && !snapshot_.actuator_error) commands_.drive_fault(now_us);
            next.last_light_us = now_us;
            next.last_error_us = now_us;
            has_feedback       = true;
        }
        if (has_feedback) next.last_feedback_us = now_us;
        snapshot_ = next;
        increment(counters_.accepted_requests);
        commands_.observe(snapshot_, now_us);
        increment(counters_.broadcasts);
        return 0; // Modbus broadcasts NEVER receive a response.
    }

    GarageCommands commands_{};
    GarageSnapshot snapshot_{};
    Counters       counters_{};
    struct NoPause {};
    std::conditional_t<PauseSupport, PauseReport, NoPause> pause_{};
    bool                                                   paused() const {
        if constexpr (PauseSupport)
            return pause_.active;
        else
            return false;
    }
    uint16_t last_action_{};
};

using Responder           = ResponderT<true>;
using ContinuousResponder = ResponderT<false>;

} // namespace supramatic::hcp
