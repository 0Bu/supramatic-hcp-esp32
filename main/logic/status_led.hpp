#pragma once
// The status LED's state -> pattern rule. Pure and host-tested (test/test_provisioning_logic.cpp);
// main/status_led.cpp renders it on the AtomS3 Lite's RGB pixel, and
// docs/LED.md is the legend. Every pattern is told apart by its shape, so a single-colour LED loses
// only the colour. The one exception is solid: Healthy (green) and Resetting (white) share it, and
// Resetting is shown only while a hand holds the button, right after the ResetArmed strobe.
#include <cstdint>

namespace supramatic::led {

// Set by the button handler; pre-empts every other state.
enum class Override : uint8_t { None, ResetArmed, Resetting };

struct Inputs {
    bool     started         = false; // the setup owner has published its state
    bool     fault           = false; // storage error, HomeKit stopped, or no way to set up Wi-Fi
    bool     setup_open      = false; // Wi-Fi commissioning is open (Matter/BLE)
    bool     wifi_configured = false; // credentials are stored or under test
    bool     wifi_testing    = false;
    bool     wifi_connected  = false;
    bool     hap_ready       = false;
    bool     paired          = false;
    bool     bus_seen        = false; // HCP bus contact
    bool     identify        = false; // HomeKit "Identify" is running
    Override button          = Override::None;
    uint32_t owner_age_ms{}; // age of the setup owner's last publication
};

inline constexpr uint32_t OWNER_MAX_AGE_MS = 2000;

// phase() below defines priority, including expiry of stale owner publications.
enum class Phase : uint8_t {
    Resetting,  // the factory reset is erasing
    ResetArmed, // button held past three seconds: release now, or the reset fires at five
    Identify,   // HomeKit "Identify"
    Fault,      // owner publication stalled, storage error, HomeKit stopped, or setup failed
    Off,        // starting
    SetupOpen,  // Wi-Fi commissioning is open (Matter/BLE)
    Connecting, // Wi-Fi test running or the stored network is not connected
    Unpaired,   // on Wi-Fi, waiting for HomeKit pairing
    BusDown,    // paired, no HCP bus contact
    Healthy,    // paired and on the bus
};

inline Phase phase(const Inputs& in) noexcept {
    if (in.button == Override::Resetting) return Phase::Resetting;
    if (in.button == Override::ResetArmed) return Phase::ResetArmed;
    if (in.started && in.owner_age_ms >= OWNER_MAX_AGE_MS) return Phase::Fault;
    if (in.identify) return Phase::Identify;
    if (in.fault) return Phase::Fault;
    if (!in.started) return Phase::Off;
    if (in.setup_open) return Phase::SetupOpen;
    if (!in.wifi_configured) return Phase::Fault; // no network and commissioning is unavailable
    if (in.wifi_testing || !in.wifi_connected) return Phase::Connecting;
    if (in.hap_ready && !in.paired) return Phase::Unpaired;
    if (!in.bus_seen) return Phase::BusDown;
    return Phase::Healthy;
}

// One repeat: `pulses` x (on for on_ms, off for off_ms), then dark for gap_ms. Solid is one pulse
// with no off time and no gap; zero pulses is dark. The colour is ignored by a single-colour LED.
struct Pattern {
    uint8_t r = 0, g = 0, b = 0;
    int     pulses = 0, on_ms = 0, off_ms = 0, gap_ms = 0;
};

inline Pattern pattern(Phase p) noexcept {
    switch (p) {
    case Phase::Resetting:
        return {255, 255, 255, 1, 500, 0, 0}; // white, solid
    case Phase::ResetArmed:
        return {255, 0, 0, 1, 60, 60, 0}; // red strobe
    case Phase::Identify:
        return {255, 255, 255, 1, 250, 250, 0}; // white, 2 Hz
    case Phase::Fault:
        return {255, 0, 0, 3, 120, 150, 1000}; // red, three blips
    case Phase::SetupOpen:
        return {0, 0, 255, 1, 1000, 1000, 0}; // blue, slow
    case Phase::Connecting:
        return {255, 160, 0, 1, 100, 100, 0}; // yellow, fast
    case Phase::Unpaired:
        return {160, 0, 255, 1, 120, 0, 1880}; // violet, one blip
    case Phase::BusDown:
        return {255, 0, 0, 2, 120, 150, 1000}; // red, two blips
    case Phase::Healthy:
        return {0, 255, 0, 1, 500, 0, 0}; // green, solid
    case Phase::Off:
    default:
        return {0, 0, 0, 0, 0, 0, 1000};
    }
}

// How long HomeKit's "Identify" shows its pattern.
inline constexpr uint32_t IDENTIFY_MS = 3000;

// One repeat in ms; never 0, so a renderer cannot spin.
inline int period_ms(const Pattern& p) noexcept {
    const int pulses   = p.pulses > 0 ? p.pulses : 0;
    const int duration = pulses * (p.on_ms + p.off_ms) + p.gap_ms;
    return duration > 0 ? duration : 1000;
}

// Whether the LED is lit `elapsed_ms` into one repeat of the pattern.
inline bool lit(const Pattern& p, int elapsed_ms) noexcept {
    if (p.pulses <= 0 || elapsed_ms < 0) return false;
    const int pulse = p.on_ms + p.off_ms;
    if (pulse <= 0 || elapsed_ms >= p.pulses * pulse) return false;
    return elapsed_ms % pulse < p.on_ms;
}

} // namespace supramatic::led
