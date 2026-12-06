// SPDX-License-Identifier: MIT
#pragma once
#include "logic/garage_state.hpp"
#include "logic/garage_commands.hpp"
#include "logic/light_target.hpp"
namespace supramatic {
bool start_hcp_responder();
bool submit_door_command(DoorCommand command, uint32_t* revision = nullptr);
bool submit_door_target(bool open, uint32_t* revision = nullptr);
bool submit_door_position(uint8_t target_200, uint32_t* revision = nullptr);
// A deferred producer preserves its original deadline; zero starts a new bounded request.
bool submit_light_command(bool on, uint64_t expires_us = 0, uint64_t* revision = nullptr);
bool toggle_light_command(uint64_t* revision = nullptr);
LightControlStatus read_light_control_status();
void               cancel_light_command();
void               inhibit_door_commands();
// Waits up to wait_ms for an active bus owner to retire queued intents and drain/acknowledge
// inhibition. Returns true immediately after retiring queues if the bus owner never started or
// failed startup so physical recovery remains possible.
bool confirm_door_inhibit(uint32_t wait_ms = 200);
void publish_control_fault(bool fault);
bool request_update_inhibit(); // Nonblocking; exclusive OTA/recovery owner only.
bool update_inhibit_acknowledged();
bool acquire_update_inhibit(); // waits for the sole owner to cancel and drain TX
bool acquire_hcp_pause(hcp::PauseReport* result = nullptr); // new receipt; never writes flash
bool hcp_pause_valid(); // current attempt only, after ACK reply TX completion
void release_update_inhibit();
void poll_hcp_diagnostics(); // Core 0 drains bounded owner events

GarageObservation read_hcp_observation(); // bounded copy; never exposes the bus owner
} // namespace supramatic
