// SPDX-License-Identifier: MIT
// Execute the actual production poll_matter_management() from main/provisioning.cpp to verify
// that pending Matter handoff recovery restart blocks credential intake and Matter polling until
// door inhibition is confirmed and esp_restart() runs.
#include "logic/setup_config.hpp"
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace {
unsigned    inhibit_calls{};
uint32_t    last_inhibit_wait_ms = 999;
bool        inhibit_confirmed{};
unsigned    restarts{};
unsigned    fault_publications{};
bool        last_control_fault{};
unsigned    persists{};
bool        persist_ok = true;
std::string diag_output;
} // namespace

void esp_restart() { ++restarts; }

namespace supramatic::diagnostics {
void print(const char* format, ...) {
    char    line[160]{};
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    diag_output += line;
}
} // namespace supramatic::diagnostics

namespace supramatic::hap_backend {
std::atomic<bool> storage_fault{};
} // namespace supramatic::hap_backend

namespace supramatic::matter_setup {
bool               recovery_needed{};
bool               has_credentials{};
setup::Credentials pending_credentials{};
unsigned           take_calls{};
unsigned           saved_calls{};
unsigned           poll_calls{};
bool               last_poll_storage_ok{};

bool recovery_restart_required() { return recovery_needed; }
bool take_credentials(setup::Credentials& credentials) {
    ++take_calls;
    if (!has_credentials) return false;
    credentials = pending_credentials;
    return true;
}
void credentials_saved() {
    ++saved_calls;
    has_credentials = false;
}
void poll(bool storage_ok) {
    ++poll_calls;
    last_poll_storage_ok = storage_ok;
}
} // namespace supramatic::matter_setup

namespace supramatic {
bool confirm_door_inhibit(uint32_t wait_ms = 200) {
    ++inhibit_calls;
    last_inhibit_wait_ms = wait_ms;
    return inhibit_confirmed;
}
void publish_control_fault(bool fault) {
    ++fault_publications;
    last_control_fault = fault;
}
} // namespace supramatic

namespace supramatic::setup {
Config      config{};
bool        storage_fault{};
bool        http_failed{};
const char* operation = "idle";

bool persist(Config next) {
    ++persists;
    if (!persist_ok) return false;
    config = next;
    return true;
}

#include "matter_management.inc"

void reset_fixture() {
    inhibit_calls        = 0;
    last_inhibit_wait_ms = 999;
    inhibit_confirmed    = false;
    restarts             = 0;
    fault_publications   = 0;
    last_control_fault   = false;
    persists             = 0;
    persist_ok           = true;
    diag_output.clear();
    hap_backend::storage_fault.store(false);
    matter_setup::recovery_needed      = false;
    matter_setup::has_credentials      = false;
    matter_setup::pending_credentials  = {};
    matter_setup::take_calls           = 0;
    matter_setup::saved_calls          = 0;
    matter_setup::poll_calls           = 0;
    matter_setup::last_poll_storage_ok = false;
    config                             = {};
    storage_fault                      = false;
    http_failed                        = false;
    operation                          = "idle";
}
} // namespace supramatic::setup

int main() {
    using namespace supramatic;
    using namespace supramatic::setup;

    // 1. Pending recovery restart with unconfirmed door inhibit must NOT fall through into
    // take_credentials() or matter_setup::poll().
    reset_fixture();
    matter_setup::recovery_needed = true;
    matter_setup::has_credentials = true;
    std::strcpy(matter_setup::pending_credentials.ssid, "GarageNet");
    std::strcpy(matter_setup::pending_credentials.password, "secretpass");
    inhibit_confirmed = false;
    poll_matter_management();
    assert(inhibit_calls == 1 && last_inhibit_wait_ms == 0);
    assert(restarts == 0);
    assert(matter_setup::take_calls == 0);
    assert(matter_setup::saved_calls == 0);
    assert(matter_setup::poll_calls == 0);
    assert(persists == 0);

    // 2. Once door inhibit confirms, esp_restart() runs and still does not fall through into
    // Matter credential intake or polling.
    inhibit_confirmed = true;
    poll_matter_management();
    assert(inhibit_calls == 2 && last_inhibit_wait_ms == 0);
    assert(restarts == 1);
    assert(diag_output.find("incomplete_handoff_restarting") != std::string::npos);
    assert(matter_setup::take_calls == 0);
    assert(matter_setup::saved_calls == 0);
    assert(matter_setup::poll_calls == 0);

    // 3. Normal operation without recovery restart saves Matter credentials and polls Matter.
    reset_fixture();
    matter_setup::has_credentials = true;
    std::strcpy(matter_setup::pending_credentials.ssid, "GarageNet");
    std::strcpy(matter_setup::pending_credentials.password, "secretpass");
    poll_matter_management();
    assert(inhibit_calls == 0 && restarts == 0);
    assert(matter_setup::take_calls == 1 && persists == 1 && matter_setup::saved_calls == 1);
    assert(std::strcmp(config.active.ssid, "GarageNet") == 0);
    assert(std::strcmp(operation, "matter_wifi_saved") == 0);
    assert(matter_setup::poll_calls == 1 && matter_setup::last_poll_storage_ok);

    // 4. Persistence failure latches storage_fault and passes storage_ok=false to matter_setup.
    reset_fixture();
    matter_setup::has_credentials = true;
    std::strcpy(matter_setup::pending_credentials.ssid, "GarageNet");
    std::strcpy(matter_setup::pending_credentials.password, "secretpass");
    persist_ok = false;
    poll_matter_management();
    assert(storage_fault && fault_publications == 1 && last_control_fault);
    assert(matter_setup::saved_calls == 0);
    assert(matter_setup::poll_calls == 1 && !matter_setup::last_poll_storage_ok);

    std::puts("Provisioning Matter management: recovery restart blocks credential intake and "
              "Matter polling until door inhibition confirms");
    return 0;
}
