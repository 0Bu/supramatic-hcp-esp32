#pragma once
// The setup button's press classifier: a stream of raw samples becomes "arm reset warning" (a
// three-second hold) or "factory reset" (a five-second hold). Pure and host-tested
// (test/test_provisioning_logic.cpp); main/provisioning.cpp samples the pin and acts.
//
// The reset erases Wi-Fi, the setup code and the HomeKit identity and pairings, so a false Reset
// costs the whole setup. Hence:
//   * a long hold, not a click, so a knocked enclosure cannot trigger it;
//   * a debounced press (BUTTON_PRESS_SAMPLES), so a contact that only flickers closed never
//     starts a hold;
//   * a debounced release (BUTTON_RELEASE_SAMPLES), so a bounce mid-hold neither restarts the
//     count nor reads as a fresh press;
//   * the setup warning two seconds before the reset, so a user who pressed by mistake lets go
//     in time;
//   * a boot gate (ButtonBootGate), so a button already held at startup (a stuck switch, a finger
//     on the button at power-up) is never a press.
//
// The hold is dated from its first pressed sample. A sampling stall is treated like a coarse
// sample period: a stall that spans a threshold reports it on the next sample, and one that spans
// both reports Reset without Setup first.
#include <cstdint>

namespace supramatic::setup {

inline constexpr uint32_t SETUP_HOLD_MS          = 3000; // warns of a pending factory reset
inline constexpr uint32_t RESET_HOLD_MS          = 5000; // erases the setup and restarts
inline constexpr int      BUTTON_PRESS_SAMPLES   = 3;    // consecutive pressed samples start a hold
inline constexpr int      BUTTON_RELEASE_SAMPLES = 3;    // consecutive released samples end it
inline constexpr uint32_t BUTTON_SAMPLE_MS       = 20;

// Aborted: released after Setup and before Reset, so the reset warning ends.
enum class ButtonEvent : uint8_t { None, Setup, Reset, Aborted };

struct ButtonState {
    bool     down        = false; // a debounced hold is in progress
    uint64_t down_at_ms  = 0;     // that hold's first pressed sample
    int      release_run = 0;     // consecutive released samples inside the hold
    bool     setup_done  = false; // Setup is behind this hold (reported, or superseded by Reset)
    bool     reset_done  = false;
    int      press_run   = 0; // consecutive pressed samples while idle
    uint64_t press_at_ms = 0; // first sample of that run; becomes down_at_ms
};

// Feed one sample (`pressed` already polarity-corrected, `now_ms` monotonic). At most one event
// per call; each fires at most once per hold. A reset that returns (it failed) leaves reset_done
// set, so the still-held button cannot retry until it is released and held again.
inline ButtonEvent button_update(ButtonState& st, bool pressed, uint64_t now_ms) {
    if (pressed) {
        st.release_run = 0;
        if (!st.down) {
            if (st.press_run == 0) st.press_at_ms = now_ms;
            if (++st.press_run < BUTTON_PRESS_SAMPLES) return ButtonEvent::None;
            st.down       = true;
            st.down_at_ms = st.press_at_ms;
            st.press_run  = 0;
            st.setup_done = false;
            st.reset_done = false;
        }
        const uint64_t held = now_ms - st.down_at_ms;
        // Reset first: one coarse sample can cross both thresholds, and then the reset is what
        // the user held for. It also closes the Setup edge for the rest of this hold.
        if (!st.reset_done && held >= RESET_HOLD_MS) {
            st.reset_done = true;
            st.setup_done = true;
            return ButtonEvent::Reset;
        }
        if (!st.setup_done && held >= SETUP_HOLD_MS) {
            st.setup_done = true;
            return ButtonEvent::Setup;
        }
        return ButtonEvent::None;
    }
    if (!st.down) { // idle: a released sample breaks a forming press
        st.press_run = 0;
        return ButtonEvent::None;
    }
    if (++st.release_run < BUTTON_RELEASE_SAMPLES) return ButtonEvent::None; // bounce
    const bool aborted = st.setup_done && !st.reset_done;
    st                 = ButtonState{};
    return aborted ? ButtonEvent::Aborted : ButtonEvent::None;
}

// A button already held when sampling starts is not a press: the pin must first read released
// for BUTTON_RELEASE_SAMPLES consecutive samples. Feed every sample here first; true once open.
struct ButtonBootGate {
    int  released_run = 0;
    bool open         = false;
};
inline bool button_boot_gate_open(ButtonBootGate& gate, bool pressed) {
    if (gate.open) return true;
    gate.released_run = pressed ? 0 : gate.released_run + 1;
    gate.open         = gate.released_run >= BUTTON_RELEASE_SAMPLES;
    return gate.open;
}

} // namespace supramatic::setup
