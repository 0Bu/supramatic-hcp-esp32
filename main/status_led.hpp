// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The status LED (legend: docs/LED.md). One task renders the pattern that logic/status_led.hpp
// chooses; everyone else only stores inputs, so no caller blocks or allocates.
#include "logic/status_led.hpp"

namespace supramatic::status_led {
void start();                            // once, before HomeKit starts; later calls do nothing
void publish(const led::Inputs& inputs); // the setup owner's state; button and identify apart
void set_button(led::Override state);    // from the button handler
void identify();                         // HomeKit "Identify": shows it for led::IDENTIFY_MS
void set_matter_identify(bool active);   // Matter owns the Start/Stop duration
} // namespace supramatic::status_led
