// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "garage_commands.hpp"

namespace supramatic {
struct LightControlStatus {
    bool     pending{}, target{};
    uint64_t revision{}, feedback_us{};
};

// HP-only intent state; never embedded in the retained ULP ABI. Callers serialize
// access. Producers change the bounded target; only the HCP owner dispatches it.
class LightTarget {
public:
    static constexpr uint64_t debounce_us = 200'000;
    enum class Kind { None, Send, Cancel, Settled };
    struct Action {
        Kind     kind{};
        bool     target{};
        uint64_t expires{}, revision{};
    };
    uint64_t request(bool target, uint64_t now, uint64_t expires, uint32_t epoch) {
        if (pending_ && epoch_ == epoch && target_ == target && now < expires_)
            return revision_; // Duplicates extend neither debounce nor deadline.
        if (++revision_ == 0) ++revision_;
        pending_ = true;
        target_  = target;
        ready_   = now + debounce_us;
        expires_ = expires;
        epoch_   = epoch;
        return revision_;
    }
    LightControlStatus status() const {
        return {pending_ || flight_, target_, revision_, feedback_us_};
    }
    void cancel_pending() {
        pending_ = false;
        if (flight_) target_ = sent_target_;
    }
    void clear() {
        pending_ = flight_ = false;
        feedback_us_       = 0;
    }
    Action poll(const GarageSnapshot& s, uint64_t now, uint32_t epoch, bool allowed) {
        const bool fresh = observation_fresh(s.bus_seen, s.last_bus_us, now, bus_max_age_us) &&
                           observation_fresh(s.light_valid, s.last_light_us, now, bus_max_age_us);
        if (!allowed || !fresh || (pending_ && epoch_ != epoch)) {
            const bool had_work = pending_ || flight_;
            clear();
            return {had_work ? Kind::Cancel : Kind::None};
        }
        if (flight_) {
            if (s.last_light_us > sent_ && s.light_on == sent_target_)
                flight_ = false;
            else if (now >= flight_expires_) {
                clear();
                return {Kind::Cancel}; // Unknown outcome cannot authorize a replay.
            }
        }
        if (!pending_) return {};
        if (now >= expires_) {
            clear();
            return {Kind::Cancel};
        }
        if (flight_) return {};
        if (s.light_on == target_) {
            pending_     = false;
            feedback_us_ = s.last_light_us;
            return {Kind::Settled, target_, expires_, revision_};
        }
        if (now < ready_) return {};
        flight_          = true;
        sent_target_     = target_;
        sent_            = now;
        flight_expires_  = expires_;
        flight_revision_ = revision_;
        return {Kind::Send, target_, expires_, revision_};
    }
    void rejected(uint64_t revision) {
        if (flight_revision_ == revision) flight_ = false;
        if (revision_ == revision) pending_ = false;
    }

private:
    bool     pending_{}, target_{}, flight_{}, sent_target_{};
    uint64_t revision_{}, ready_{}, expires_{}, sent_{}, flight_expires_{}, flight_revision_{},
        feedback_us_{};
    uint32_t epoch_{};
};
} // namespace supramatic
