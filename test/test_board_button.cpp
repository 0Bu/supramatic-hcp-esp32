#include "diagnostics.hpp"
namespace diagnostics = supramatic::diagnostics;
// SPDX-License-Identifier: MIT
// Compile the actual gesture handler and factory reset for the sole supported AtomS3 Lite/A131
// mapping.
#include "board_profile.hpp"
#include "matter_setup.hpp"
#include "ota.hpp"
#include "logic/setup_button.hpp"
#include "logic/status_led.hpp"
#include "nvs.h"
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>
using gpio_num_t = int;
static_assert(supramatic::board::button_gpio == 41 && supramatic::board::rx_gpio == 5 &&
              supramatic::board::tx_gpio == 6);
namespace {
bool                     pressed{};
uint64_t                 clock_ms{};
std::vector<std::string> handles, erased;
std::string              failing; // namespace whose erase fails
size_t                   legacy_used_entries = 1;
unsigned                 commits{}, closes{}, restarts{}, command_inhibits{}, readbacks{};
unsigned                 inhibit_confirms{};
bool                     inhibit_confirmed = true;
} // namespace
const char* esp_err_to_name(esp_err_t) { return "ESP_FAIL"; }
esp_err_t   nvs_open(const char* name, int mode, nvs_handle_t* handle) {
    assert(mode == NVS_READONLY || mode == NVS_READWRITE);
    if (mode == NVS_READONLY && std::string(name) == "OTA") return ESP_ERR_NVS_NOT_FOUND;
    handles.emplace_back(name);
    *handle = static_cast<nvs_handle_t>(handles.size());
    return ESP_OK;
}
esp_err_t nvs_erase_all(nvs_handle_t handle) {
    if (handles.at(handle - 1) == failing) return ESP_FAIL;
    erased.push_back(handles.at(handle - 1));
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t) {
    ++commits;
    return ESP_OK;
}
esp_err_t nvs_get_used_entry_count(nvs_handle_t handle, size_t* used) {
    const auto& ns = handles.at(handle - 1);
    ++readbacks;
    *used = std::find(erased.begin(), erased.end(), ns) != erased.end() ? 0
            : (ns == "CHAR")                                            ? legacy_used_entries
                                                                        : 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t) { ++closes; }
void esp_restart() { ++restarts; } // returns here; the device does not
#define pdMS_TO_TICKS(ms) (ms)
unsigned delayed_ms{};
void     vTaskDelay(unsigned ms) { delayed_ms += ms; }
namespace supramatic::status_led {
std::vector<led::Override> shown;
void                       set_button(led::Override state) { shown.push_back(state); }
} // namespace supramatic::status_led

namespace supramatic {
void publish_control_fault(bool) {}
void inhibit_door_commands() { ++command_inhibits; }
bool confirm_door_inhibit(uint32_t = 200) {
    ++inhibit_confirms;
    return inhibit_confirmed;
}
} // namespace supramatic
namespace supramatic::ota {
bool transaction_active{};
bool busy() { return transaction_active; }
bool try_management() { return !transaction_active; }
void end_management() {}
} // namespace supramatic::ota
#if CONFIG_SUPRAMATIC_MATTER_SETUP
namespace supramatic::matter_setup {
bool erase() { return true; }
} // namespace supramatic::matter_setup
#endif
namespace supramatic::setup {
bool           reset_pending{};
bool           storage_fault{};
const char*    operation = "idle";
uint64_t       last_button_sample{};
ButtonBootGate button_gate;
ButtonState    button_state;
unsigned       openings{};
void           start_window() { ++openings; }
int            gpio_get_level(gpio_num_t pin) {
    assert(pin == board::button_gpio);
    return pressed ? 0 : 1;
}
namespace hap_backend {
esp_err_t erase() { return ESP_OK; }
} // namespace hap_backend
#include "button_method.inc"
} // namespace supramatic::setup
using supramatic::led::Override;
using supramatic::setup::openings;
using supramatic::status_led::shown;

void samples(bool down, unsigned count) {
    pressed = down;
    while (count--) {
        clock_ms += 20;
        supramatic::setup::poll_button(clock_ms);
    }
}
const std::vector<std::string> all{"sm_setup", "SRP", "HAP", "CHAR", "WIFI"};

int main() {
    // A held boot strap never opens setup until released after normal boot.
    samples(true, 300);
    assert(openings == 0 && restarts == 0 && command_inhibits == 0);
    samples(false, 3);
    // Short holds have no HomeKit/setup side effects; setup remains entirely in the UI.
    for (unsigned held : {50U, 100U}) {
        samples(true, held);
        samples(false, 3);
        assert(openings == 0 && restarts == 0 && erased.empty());
    }
    // Three seconds only show a warning; holding to five seconds resets and restarts.
    samples(true, 149);
    assert(openings == 0);
    samples(true, 3);
    assert(openings == 0 && restarts == 0);
    assert(shown == std::vector<Override>{Override::ResetArmed}); // the reset warning starts
    samples(true, 98);
    assert(restarts == 0 && erased.empty() && command_inhibits == 0);
    samples(true, 1);
    assert(restarts == 1 && erased == all && commits == all.size() && closes == handles.size() &&
           readbacks > all.size());
    assert(command_inhibits == 1);
    assert((shown == std::vector<Override>{Override::ResetArmed, Override::Resetting}));
    assert(delayed_ms >= 1000); // the reset light stays visible before the restart
    // One reset per hold, however long it lasts.
    samples(true, 300);
    assert(openings == 0 && restarts == 1);
    samples(false, 3);
    // Released between three and five seconds: no setup network is created, and the warning ends.
    shown.clear();
    samples(true, 160);
    samples(false, 3);
    assert(openings == 0 && restarts == 1);
    assert((shown == std::vector<Override>{Override::ResetArmed, Override::None}));
    // A brief release/bounce neither re-arms the hold nor restarts its clock.
    samples(true, 160);
    samples(false, 2);
    samples(true, 50);
    assert(openings == 0 && restarts == 1);
    samples(true, 40);
    assert(restarts == 2);
    samples(false, 3);
    // A failed erase continues with the other namespaces, never restarts and fails closed; a new
    // hold retries.
    erased.clear();
    failing = "HAP";
    shown.clear();
    samples(true, 251);
    assert(restarts == 2 && supramatic::setup::storage_fault);
    assert(command_inhibits == 3); // Every attempted reset inhibits commands before erasing.
    // A failed reset hands the LED back; the fault pattern takes over.
    assert((shown ==
            std::vector<Override>{Override::ResetArmed, Override::Resetting, Override::None}));
    assert((erased == std::vector<std::string>{"sm_setup", "SRP", "CHAR", "WIFI"}));
    samples(true, 300);
    assert(restarts == 2);
    samples(false, 3);
    failing.clear();
    erased.clear();
    samples(true, 251);
    assert(restarts == 3 && erased == all);
    erased.clear();
    supramatic::ota::transaction_active = true;
    supramatic::setup::factory_reset();
    assert(supramatic::setup::reset_pending && erased.empty() && restarts == 3);
    supramatic::ota::transaction_active = false;
    supramatic::setup::factory_reset();
    assert(!supramatic::setup::reset_pending && erased == all && restarts == 4);
    // Delayed bus-owner inhibition acknowledgement defers NVS erasure until confirmed.
    erased.clear();
    inhibit_confirmed          = false;
    const auto confirms_before = inhibit_confirms;
    supramatic::setup::factory_reset();
    assert(supramatic::setup::reset_pending && erased.empty() && restarts == 4 &&
           inhibit_confirms == confirms_before + 1);
    supramatic::setup::factory_reset();
    assert(supramatic::setup::reset_pending && erased.empty() && restarts == 4 &&
           inhibit_confirms == confirms_before + 2);
    inhibit_confirmed = true;
    supramatic::setup::factory_reset();
    assert(!supramatic::setup::reset_pending && erased == all && restarts == 5 &&
           inhibit_confirms == confirms_before + 3);
    std::printf(
        "Board %s: actual button pin, release-before-hold, debounce, 3-s warning, 5-s reset "
        "and one-shot passed\n",
        supramatic::board::name);
}
