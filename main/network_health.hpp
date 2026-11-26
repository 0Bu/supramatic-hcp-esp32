// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "logic/network_watch.hpp"
namespace supramatic::network {
struct Control {
    bool     blocked{}, allow_probe{}, attempting{}, lease{}, service_fault{};
    uint32_t association{}, leases{};
    int      disconnect_reason{};
};
// Owner-only. Callbacks only publish tagged atomic results; no network owner or permanent task.
Recovery        poll(uint64_t now, const Control& control);
const Snapshot& snapshot();
void            recovery_result(Recovery recovery, bool accepted);
bool            start_dhcp();
void            suspend(); // cancel transient SDK work before the owner enters recovery
} // namespace supramatic::network
