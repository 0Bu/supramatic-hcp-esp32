// SPDX-License-Identifier: MIT
#pragma once
#include "garage_commands.hpp"

namespace supramatic {
// HP-only reporting. The adapter may accept a command without sending a pulse,
// and a subsequent drive report can also reflect an independent external action.
class DoorReceipt {
public:
    static constexpr uint64_t travel_timeout_us = 45'000'000;

    void begin(uint32_t revision, DoorCommand command, uint64_t now, uint64_t expires,
               uint64_t broadcast_us) {
        receipt_        = {revision, command, DoorReceiptState::Planning};
        started_        = now;
        expires_        = expires;
        travel_expires_ = 0;
        broadcast_us_   = broadcast_us;
    }
    void limit(uint64_t expires) {
        if (expires < expires_) expires_ = expires;
    }
    void stage(bool accepted) {
        if (pending())
            receipt_.state = accepted ? DoorReceiptState::Staged : DoorReceiptState::Rejected;
        else if (!accepted && active())
            receipt_.state = DoorReceiptState::Rejected;
    }
    void finish(DoorReceiptState state) {
        if (active()) receipt_.state = state;
    }
    void observe(const GarageObservation& observation, uint64_t now, uint64_t broadcast_us) {
        if (!active()) return;
        if (receipt_.command == DoorCommand::Position && observation.door_control.pending &&
            observation.door_control.revision == receipt_.revision &&
            observation.door_control.expires_us > expires_) {
            expires_ = observation.door_control.expires_us;
        }
        if (pending() || receipt_.command == DoorCommand::Position) {
            if (now >= expires_) {
                finish(DoorReceiptState::Expired);
                return;
            }
        } else if (now >= travel_expires_) {
            finish(DoorReceiptState::Unknown);
            return;
        }
        const auto& drive = observation.garage;
        // A partial broadcast can leave the decoded state from an older frame in the snapshot.
        // Use the raw broadcast time because the ULP adapter remaps cached timestamps.
        if (!observation.responder_ready || broadcast_us <= broadcast_us_ ||
            !drive.raw_feedback_valid || drive.last_broadcast_us != drive.last_state_us ||
            drive.last_state_us <= started_ || !command_feedback_valid(drive, now))
            return;
        if (receipt_.command == DoorCommand::Position) {
            if (observation.door_control.pending &&
                observation.door_control.revision == receipt_.revision &&
                observation.door_control.has_position &&
                drive.state ==
                    (observation.door_control.open ? DoorState::Opening : DoorState::Closing))
                receipt_.state = DoorReceiptState::DirectionObserved;
            return;
        }
        const bool stop = receipt_.command == DoorCommand::Stop;
        const bool open = receipt_.command == DoorCommand::Open;
        if (stop ? !door_moving(drive.state)
                 : drive.state == (open ? DoorState::Open : DoorState::Closed)) {
            receipt_.state = DoorReceiptState::TargetObserved;
        } else if (!stop && drive.state == (open ? DoorState::Opening : DoorState::Closing)) {
            if (receipt_.state != DoorReceiptState::DirectionObserved) {
                receipt_.state  = DoorReceiptState::DirectionObserved;
                travel_expires_ = now + travel_timeout_us;
                broadcast_us_   = broadcast_us;
            }
        } else if (!stop && receipt_.state == DoorReceiptState::DirectionObserved) {
            receipt_.state = DoorReceiptState::Unknown;
        }
    }
    DoorCommandReceipt status() const { return receipt_; }

private:
    bool pending() const {
        return receipt_.state == DoorReceiptState::Planning ||
               receipt_.state == DoorReceiptState::Staged;
    }
    bool active() const {
        return pending() || receipt_.state == DoorReceiptState::DirectionObserved;
    }
    DoorCommandReceipt receipt_{};
    uint64_t           started_{}, expires_{}, travel_expires_{}, broadcast_us_{};
};
} // namespace supramatic
