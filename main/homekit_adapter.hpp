// SPDX-License-Identifier: MIT
#pragma once
namespace supramatic {
bool initialize_homekit();
void refresh_homekit(); // queues refreshes on the native HAP database owner
void run_homekit();
} // namespace supramatic
