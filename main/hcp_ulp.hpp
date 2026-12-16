// SPDX-License-Identifier: MIT
#pragma once
#include "ulp/resident_view.hpp"
namespace supramatic {
class UlpHcpBus {
public:
    bool                  start();
    bool                  poll(uint64_t now_us); // Signals loss of the previous control lease.
    void                  set_inhibited(bool value);
    void                  set_diagnostics(bool enabled);
    bool                  drained() const;
    bool                  update_inhibit_confirmed(uint64_t now_us) const;
    bool                  reset_inhibit_confirmed(uint64_t now_us) const;
    static uint64_t       motion_clock_ticks();
    uint64_t              motion_feedback_ticks() const;
    bool                  submit(DoorCommand command, uint64_t now_us, uint64_t expires,
                                 uint64_t admission_ticks = 0, uint64_t position_window_us = 0);
    void                  cancel_commands();
    void                  cancel_motion();
    void                  cancel_light();
    const GarageSnapshot& snapshot() const { return garage_; }
    uint64_t              raw_broadcast_us() const { return report_.garage.last_broadcast_us; }
    const hcp::Counters&  counters() const { return counters_; }
    const BusDiagnostics& diagnostics() const { return diagnostics_; }
    uint32_t              expired_intents() const { return report_.state.expired_intents; }
    uint16_t              take_last_action();
    bool                  healthy() const { return healthy_; }
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    bool reattach(); // same owner task, after an explicitly recorded keeper handoff
#endif
    // The experimental backend never claims a drive pause ACK or OTA permission.
    void                    request_pause(uint64_t, uint32_t) { pause_.transport_fault = true; }
    void                    end_pause() { pause_ = {}; }
    void                    poll_pause(uint64_t) {}
    const hcp::PauseReport& pause() const { return pause_; }

private:
    bool publish_control(uint64_t now_us);
    bool read_report(ulp::ResidentReport& report, uint32_t* observed_sequence = nullptr) const;
    bool read_state(ulp::State& state) const;
    ulp::ResidentReport     report_{};
    ulp::Control            control_{};
    ulp::HpControlPublisher publisher_{};
    ulp::HpReportFreshness  report_freshness_{};
    GarageSnapshot          garage_{};
    hcp::Counters           counters_{};
    BusDiagnostics          diagnostics_{};
    hcp::PauseReport        pause_{};
    uint32_t                hz_{}, cookie_{}, drain_sequence_{}, action_sequence_{};
    uint64_t                next_control_us_{}, next_report_us_{}, inhibit_published_us_{};
    bool                    started_{}, healthy_{}, report_recent_{}, inhibit_published_{};
    bool                    reattaching_{};
};
} // namespace supramatic
