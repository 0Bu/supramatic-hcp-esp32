// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
namespace supramatic::setup {
bool initialize(); // before HAP starts; checked project store + native network owner
bool start();      // after accessory creation; bounded HTTP server + event subscription
void poll();       // exclusively from HomeKit owner, never HTTP callback
void authenticated_homekit_read(); // consumed from the authenticated native HAP callback
// When HomeKit cannot start or stops: keeps the button's five-second reset. Does not return on
// the device.
void run_recovery_button();
} // namespace supramatic::setup
