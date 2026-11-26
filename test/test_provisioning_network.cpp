// Actual production restart methods: station-only initialization and STOP-barrier recovery.
#include "logic/setup_config.hpp"
#include "esp_err.h"
#include "esp_log.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace supramatic::setup;
namespace supramatic::matter_setup {
bool network_owned{};
bool owns_network() { return network_owned; }
} // namespace supramatic::matter_setup
namespace matter_setup      = supramatic::matter_setup;
constexpr int WIFI_MODE_OFF = 0, WIFI_MODE_STA = 1;
struct FakeWifi {
    int      mode         = WIFI_MODE_OFF;
    bool     begin_result = true, enable_result = true;
    unsigned enables{}, disables{}, begins{};
    char     last_ssid[33]{};
    int      getMode() { return mode; }
    bool     enableSTA(bool enabled) {
        if (enabled)
            ++enables;
        else
            ++disables;
        if (!enable_result) return false;
        mode = enabled ? WIFI_MODE_STA : WIFI_MODE_OFF;
        return true;
    }
    bool begin(const char* ssid, const char*) {
        assert(mode == WIFI_MODE_STA);
        ++begins;
        std::strcpy(last_ssid, ssid);
        return begin_result;
    }
} radio;
namespace wifi {
int  mode() { return radio.getMode(); }
bool enable_station(bool enabled) { return radio.enableSTA(enabled); }
bool begin(const char* ssid, const char* password) { return radio.begin(ssid, password); }
} // namespace wifi
Config                config;
bool                  storage_fault{}, waiting_for_stop{}, radio_failed{};
uint32_t              station_deferrals{};
uint64_t              stop_deadline{}, lease_since{};
std::atomic<int>      disconnect_reason{};
std::atomic<uint32_t> station_stops{}, associations{}, leases{};
std::atomic<bool>     station_attempt_active{};
uint32_t              stop_baseline{}, association_baseline{}, lease_baseline{};
uint64_t              now_ms() { return 100; }
#include "network_methods.inc"
void reset(bool candidate = true) {
    config = {};
    if (candidate) {
        config.wifi_pending = 1;
        std::strcpy(config.candidate.ssid, "candidate-network");
    }
    radio         = {};
    storage_fault = waiting_for_stop = radio_failed = false;
    station_attempt_active                          = false;
    station_deferrals                               = 0;
    stop_deadline = lease_since = 0;
    stop_baseline = association_baseline = lease_baseline = 0;
    disconnect_reason                                     = 202;
    station_stops                                         = 2;
    associations                                          = 4;
    leases                                                = 7;
}
int main() {
    reset();
    matter_setup::network_owned = true;
    assert(connect_current() && radio.begins == 0);
    scheduled_connect();
    assert(radio.begins == 0 && radio.enables == 0 && radio.disables == 0);
    matter_setup::network_owned = false;
    reset();
    assert(reconnect());
    assert(!waiting_for_stop && !radio_failed && radio.mode == WIFI_MODE_STA);
    assert(radio.enables == 1 && radio.disables == 0 && radio.begins == 1);
    assert(std::strcmp(radio.last_ssid, "candidate-network") == 0);
    assert(association_baseline == 4 && lease_baseline == 7 && disconnect_reason == 0);
    associations = 5;
    leases       = 8;
    assert(connect_current() && connect_current()); // Owner polls during the same attempt.
    assert(radio.begins == 1 && association_baseline == 4 && lease_baseline == 7);
    station_attempt_active = false; // Confirmed disconnect: a new attempt is allowed.
    assert(connect_current() && radio.begins == 2);
    assert(association_baseline == 5 && lease_baseline == 8);

    reset(false);
    assert(reconnect());
    assert(radio.mode == WIFI_MODE_OFF && radio.enables == 0 && radio.begins == 0);

    reset();
    radio.mode = WIFI_MODE_STA;
    assert(reconnect() && waiting_for_stop && radio.mode == WIFI_MODE_OFF);
    assert(radio.disables == 1 && radio.begins == 0);
    assert(connect_current() && radio.begins == 0); // Owner cannot skip STOP.
    advance_station_restart(1000);
    assert(waiting_for_stop && radio.begins == 0);
    station_stops++;
    advance_station_restart(1001);
    assert(!waiting_for_stop && !radio_failed && radio.mode == WIFI_MODE_STA);
    assert(radio.begins == 1 && radio.enables == 1);

    reset(false); // An empty rollback must leave the station disabled.
    radio.mode = WIFI_MODE_STA;
    assert(reconnect() && waiting_for_stop);
    station_stops++;
    advance_station_restart(200);
    assert(!waiting_for_stop && !radio_failed && radio.mode == WIFI_MODE_OFF);
    assert(radio.enables == 0 && radio.begins == 0);

    reset(false);
    std::strcpy(config.active.ssid, "previous-network");
    radio.mode = WIFI_MODE_STA;
    assert(reconnect() && waiting_for_stop);
    station_stops++;
    advance_station_restart(200);
    assert(radio.mode == WIFI_MODE_STA && radio.begins == 1);
    assert(std::strcmp(radio.last_ssid, "previous-network") == 0);

    reset();
    radio.mode = WIFI_MODE_STA;
    assert(reconnect());
    advance_station_restart(stop_deadline);
    assert(!waiting_for_stop && radio_failed && radio.begins == 0);

    reset();
    radio.enable_result = false;
    assert(!reconnect() && radio_failed && !waiting_for_stop && radio.begins == 0);
    reset();
    radio.mode          = WIFI_MODE_STA;
    radio.enable_result = false;
    assert(!reconnect() && radio_failed && !waiting_for_stop && radio.begins == 0);
    reset();
    radio.begin_result = false;
    assert(!reconnect() && radio_failed && radio.begins == 1);
    assert(!station_attempt_active);

    // Existing credentials and pending trials recover using only the station.
    reset(false);
    std::strcpy(config.active.ssid, "previous-network");
    radio.mode = WIFI_MODE_STA;
    scheduled_connect();
    assert(radio.begins == 1 && station_deferrals == 0);
    reset(); // a pending user trial is never deferred
    radio.mode = WIFI_MODE_STA;
    scheduled_connect();
    assert(radio.begins == 1 && station_deferrals == 0);
    assert(std::strcmp(radio.last_ssid, "candidate-network") == 0);
    reset(false); // explicit rollback reconnects are never deferred either
    std::strcpy(config.active.ssid, "previous-network");
    assert(reconnect() && radio.begins == 1 && station_deferrals == 0);
    std::puts("Production WLAN restart: station-only initialization, fresh trial, STOP barrier, "
              "empty/known rollback and driver errors passed");
}
