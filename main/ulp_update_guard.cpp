// SPDX-License-Identifier: MIT
#include "ulp_update_guard.hpp"
#include "logic/ulp_continuation.hpp"
#include "ulp_flash_probe.hpp"
#include "ulp_product_contract.h"
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
#include "ulp/resident_image.hpp"
#include "hcp_ulp_migration.hpp"
#endif
#include "hcp_bus_esp32.hpp"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstdio>
extern "C" supramatic::ulp::continuation::Receipt hcp_ulp_update_receipt;
namespace supramatic::ulp_update {
namespace {
namespace c = ulp::continuation;
const uint8_t* contract() {
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    return reinterpret_cast<const uint8_t*>(&ulp::active_contract());
#else
    static constexpr uint8_t expected[128] = HCP_ULP_CONTRACT_BYTES;
    return expected;
#endif
}
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
c::Receipt   work{};
bool         authorized_boot{}, root_accepted{}, disconnected_boot_flag{};
uint8_t      accepted_root[32]{};
struct QuietWindow {
    uint64_t since;
    uint32_t cookie, count, polls;
};
struct QuietBusWindow {
    uint64_t since;
    uint32_t cookie, accepted, polls, replies, scans;
};
constexpr uint64_t crc_quiet_us = 10'000'000;
QuietWindow        quiet{};
QuietBusWindow     quiet_bus{};
c::Receipt         snapshot() {
    portENTER_CRITICAL(&mux);
    const auto r = work;
    portEXIT_CRITICAL(&mux);
    return r;
}
void publish(c::Receipt r) {
    r.check = c::checksum(r);
    portENTER_CRITICAL(&mux);
    work                   = r;
    hcp_ulp_update_receipt = r;
    portEXIT_CRITICAL(&mux);
}
ulp::flash::Receipt evidence() {
    ulp::flash::Receipt f{};
    flash_probe::evidence(f);
    return f;
}
const uint8_t* elf() { return esp_app_get_description()->app_elf_sha256; }
bool           state(uint32_t value, uint32_t expected = 0) {
    portENTER_CRITICAL(&mux);
    const bool allowed = (work.magic == c::live_magic || work.magic == c::disconnected_magic) &&
                         (!expected || (c::any_valid(work) && work.state == expected));
    if (allowed) {
        work.state             = value;
        work.check             = c::checksum(work);
        hcp_ulp_update_receipt = work;
    }
    portEXIT_CRITICAL(&mux);
    return allowed;
}
bool disconnected_source_allowed(const c::Receipt& old, const uint8_t* running_elf,
                                 const GarageObservation& o, uint64_t now) {
    if (flash_probe::faulted() || flash_probe::busy() || !disconnected_ready(o, now)) return false;
    if (old.magic == 0) return true;
    return c::any_valid(old) &&
           ((old.state == c::Confirmed && !std::memcmp(old.to, running_elf, 32)) ||
            (old.state == c::Retryable && !std::memcmp(old.from, running_elf, 32)));
}
} // namespace
void initialize(bool pending) {
    quiet                  = {};
    quiet_bus              = {};
    authorized_boot        = false;
    root_accepted          = false;
    disconnected_boot_flag = false;
    auto r                 = hcp_ulp_update_receipt;
    if (esp_reset_reason() == ESP_RST_POWERON ||
        (r.magic != c::live_magic && r.magic != c::disconnected_magic)) {
        if (esp_reset_reason() == ESP_RST_POWERON) hcp_ulp_ota_watermarks = {};
        hcp_ulp_ota_watermarks.upload = {};
        publish({});
        return;
    }
    const auto f = hcp_ulp_flash_receipt;
    auto       o = read_hcp_observation();
    // Readiness can precede the other core's first snapshot publication.
    // This only waits for publication; the LP is never reset or reinitialized.
    for (unsigned i = 0; !o.transport.ulp.verified_at_boot && i < 100; ++i) {
        vTaskDelay(pdMS_TO_TICKS(1));
        o = read_hcp_observation();
    }
    const bool disconnected_entry = r.magic == c::disconnected_magic;
    if (disconnected_entry) {
        if (!c::disconnected_valid(r) || std::memcmp(r.contract, contract(), 128) ||
            !o.transport.ulp.verified_at_boot || o.transport.ulp.cookie != r.cookie ||
            o.transport.ulp.entries != 1) {
            r.state = c::Failed;
            publish(r);
            return;
        }
    } else if (!c::root_valid(r, f, contract()) || !o.transport.ulp.verified_at_boot ||
               o.transport.ulp.cookie != r.cookie || o.transport.ulp.entries != 1) {
        r.state = c::Failed;
        publish(r);
        return;
    }
    const bool target = !std::memcmp(r.to, elf(), 32), sender = !std::memcmp(r.from, elf(), 32);
    if (!disconnected_entry && (target || sender) && c::root_valid(r, f, contract())) {
        root_accepted = true;
        std::memcpy(accepted_root, r.root, 32);
    }
    if (pending && target && r.state == c::Selected && esp_reset_reason() == ESP_RST_SW) {
        authorized_boot        = true;
        disconnected_boot_flag = disconnected_entry;
        r.state                = c::Probation;
    } else if (!pending && sender && r.state == c::Selected) {
        // Reset before the candidate actually booted. Reconcile native selection.
        r.state = c::Cancelling;
    } else if (pending || !((target && (r.state == c::Confirmed || r.state == c::CommitReady)) ||
                            (sender && (r.state == c::Retryable || r.state == c::Cancelling)))) {
        // Includes an interrupted upload and the parent's normal rollback boot.
        // The old valid app may restore ordinary fresh-feedback control; OTA stays blocked.
        r.state = c::Failed;
    }
    publish(r);
}
bool recover_confirmed_boot() {
    const auto r = snapshot();
    if (r.state == c::Confirmed) return true;
    if (r.state != c::CommitReady) return false;
    const auto o     = read_hcp_observation();
    const auto count = o.counters.crc_errors;
    const bool coherent =
        r.magic == c::disconnected_magic
            ? (c::disconnected_valid(r) && !std::memcmp(r.contract, contract(), 128) &&
               r.cookie == o.transport.ulp.cookie && r.bit_cycles == o.transport.ulp.bit_cycles &&
               r.root_check == o.counters.accepted_requests && r.scans == o.counters.scan_polls &&
               r.polls == o.counters.status_polls && r.replies == o.transport.replies)
            : (ulp::watermark_matches(hcp_ulp_ota_watermarks.upload, r.cookie, r.nonce, count) &&
               r.scans == o.counters.scan_polls && r.bit_cycles == o.transport.ulp.bit_cycles &&
               r.epoch != o.transport.ulp.control_epoch && r.polls <= o.counters.status_polls &&
               r.replies <= o.transport.replies);
    if (coherent) return confirmed();
    failed();
    return false;
}
void probation_timeout() {
    // Keep the prepared record if the SDK commit might already have succeeded.
    const auto stage = snapshot().state;
    if (stage != c::CommitReady && stage != c::Confirmed) failed();
}
const uint8_t* inherited_root() { return root_accepted ? accepted_root : nullptr; }
bool           boot_authorized() { return authorized_boot; }
bool           disconnected_boot() { return disconnected_boot_flag; }
bool           disconnected_active() { return snapshot().magic == c::disconnected_magic; }
void           observe_crc() {
    const auto o       = read_hcp_observation();
    const auto now     = static_cast<uint64_t>(esp_timer_get_time());
    const auto count   = o.counters.crc_errors;
    const auto cookie  = o.transport.ulp.cookie;
    const bool healthy = count && c::live(o, now, count);
    const bool silent  = ulp::resident_intact(o, now) && ulp::bus_absent(o, now) &&
                        (!o.garage.bus_seen || (now >= o.garage.last_bus_us &&
                                                now - o.garage.last_bus_us >= bus_max_age_us));
    portENTER_CRITICAL(&mux);
    if (!healthy)
        quiet = {};
    else if (!quiet.since || quiet.cookie != cookie || quiet.count != count ||
             quiet.polls > o.counters.status_polls)
        quiet = {now, cookie, count, o.counters.status_polls};
    if (!silent)
        quiet_bus = {};
    else if (!quiet_bus.since || quiet_bus.cookie != cookie ||
             quiet_bus.accepted != o.counters.accepted_requests ||
             quiet_bus.polls != o.counters.status_polls ||
             quiet_bus.replies != o.transport.replies || quiet_bus.scans != o.counters.scan_polls)
        quiet_bus = {now,
                               cookie,
                               o.counters.accepted_requests,
                               o.counters.status_polls,
                               o.transport.replies,
                               o.counters.scan_polls};
    portEXIT_CRITICAL(&mux);
}
bool crc_ready(const GarageObservation& o, uint64_t now) {
    const auto count = o.counters.crc_errors;
    if (!count) return true;
    portENTER_CRITICAL(&mux);
    const auto observed = quiet;
    portEXIT_CRITICAL(&mux);
    return count != UINT32_MAX && observed.since && observed.cookie == o.transport.ulp.cookie &&
           observed.count == count && now >= observed.since &&
           now - observed.since >= crc_quiet_us && o.counters.status_polls > observed.polls;
}
bool disconnected_ready(const GarageObservation& o, uint64_t now) {
    if (ulp::cold_disconnected(o, now)) return true;
    if (!ulp::resident_intact(o, now) || !ulp::bus_absent(o, now)) return false;
    portENTER_CRITICAL(&mux);
    const auto observed = quiet_bus;
    portEXIT_CRITICAL(&mux);
    return observed.since && observed.cookie == o.transport.ulp.cookie &&
           observed.accepted == o.counters.accepted_requests &&
           observed.polls == o.counters.status_polls && observed.replies == o.transport.replies &&
           observed.scans == o.counters.scan_polls && now >= observed.since &&
           now - observed.since >= ulp::disconnected_quiet_us;
}
bool disconnected_ready() {
    const auto o = read_hcp_observation();
    return disconnected_ready(o, static_cast<uint64_t>(esp_timer_get_time()));
}
Eligibility eligibility(const ulp::RestartReceipt& restart) {
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    if (!ulp_migration::motion_allowed()) return Eligibility::Blocked;
#endif
    const auto o   = read_hcp_observation();
    const auto f   = evidence();
    const auto r   = snapshot();
    const auto now = static_cast<uint64_t>(esp_timer_get_time());
    if (r.state == c::Failed || r.state == c::Cancelling || r.state == c::CommitReady ||
        (r.state >= c::Receiving && r.state <= c::Probation))
        return Eligibility::Blocked;
    if (crc_ready(o, now) &&
        c::source(r, f, restart, elf(), contract(), o, now, o.counters.crc_errors))
        return Eligibility::Live;
    if (disconnected_source_allowed(r, elf(), o, now)) return Eligibility::Disconnected;
    return Eligibility::Blocked;
}
bool eligible(const ulp::RestartReceipt& restart) {
    return eligibility(restart) != Eligibility::Blocked;
}
bool recovery_ready(const GarageObservation& o) {
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    if (!ulp_migration::motion_allowed()) return false;
#endif
    const auto now = static_cast<uint64_t>(esp_timer_get_time());
    if (!crc_ready(o, now) || !c::live(o, now, o.counters.crc_errors)) return false;
    portENTER_CRITICAL(&mux);
    const bool ok = c::fault_recovery_receipt(work);
    portEXIT_CRITICAL(&mux);
    return ok;
}
bool begin(const uint8_t* target, uint32_t nonce, const ulp::RestartReceipt& restart) {
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    if (!ulp_migration::motion_allowed()) return false;
#endif
    const auto o   = read_hcp_observation();
    const auto f   = evidence();
    const auto old = snapshot();
    const auto now = static_cast<uint64_t>(esp_timer_get_time());
    if (!nonce || nonce == old.nonce || !std::memcmp(target, elf(), 32)) return false;
    if (o.transport.ulp.inhibited && crc_ready(o, now) &&
        c::source(old, f, restart, elf(), contract(), o, now, o.counters.crc_errors)) {
        c::Receipt r{};
        r.magic  = c::live_magic;
        r.state  = c::Receiving;
        r.cookie = o.transport.ulp.cookie;
        r.nonce  = nonce;
        std::memcpy(r.from, elf(), 32);
        std::memcpy(r.to, target, 32);
        std::memcpy(r.root, f.elf, 32);
        std::memcpy(r.contract, contract(), 128);
        r.root_nonce                  = f.nonce;
        r.root_check                  = f.check;
        r.gap                         = o.transport.ulp.max_status_gap_ticks;
        r.scans                       = o.counters.scan_polls;
        r.polls                       = o.counters.status_polls;
        r.replies                     = o.transport.replies;
        r.bit_cycles                  = o.transport.ulp.bit_cycles;
        r.epoch                       = o.transport.ulp.control_epoch;
        hcp_ulp_ota_watermarks.upload = ulp::watermark(r.cookie, nonce, o.counters.crc_errors);
        publish(r);
        return true;
    }
    if (update_inhibit_acknowledged() && disconnected_source_allowed(old, elf(), o, now) &&
        (flash_probe::available() || flash_probe::retire_passed())) {
        c::Receipt r{};
        r.magic  = c::disconnected_magic;
        r.state  = c::Receiving;
        r.cookie = o.transport.ulp.cookie;
        r.nonce  = nonce;
        std::memcpy(r.from, elf(), 32);
        std::memcpy(r.to, target, 32);
        std::memcpy(r.contract, contract(), 128);
        r.root_check                  = o.counters.accepted_requests;
        r.scans                       = o.counters.scan_polls;
        r.polls                       = o.counters.status_polls;
        r.replies                     = o.transport.replies;
        r.bit_cycles                  = o.transport.ulp.bit_cycles;
        r.epoch                       = o.transport.ulp.control_epoch;
        hcp_ulp_ota_watermarks.upload = {};
        publish(r);
        return true;
    }
    return false;
}
ProbationContinuity probation_continuity(const GarageObservation& o, uint64_t now_us) {
    const auto r = snapshot();
    if (r.magic == c::disconnected_magic) {
        if (flash_probe::faulted()) return ProbationContinuity::Lost;
        return c::disconnected_continuity_intact(r, elf(), contract(), o, now_us)
                   ? ProbationContinuity::Held
                   : ProbationContinuity::Lost;
    }
    const auto f     = evidence();
    const auto count = o.counters.crc_errors;
    if (!ulp::watermark_matches(hcp_ulp_ota_watermarks.upload, r.cookie, r.nonce, count))
        return ProbationContinuity::Lost;
    switch (c::continuity_state(r, f, elf(), contract(), o, now_us, count)) {
    case c::ContinuityState::Held:
        return ProbationContinuity::Held;
    case c::ContinuityState::AwaitingFirstStatus:
        return ProbationContinuity::AwaitingFirstStatus;
    case c::ContinuityState::Lost:
        break;
    }
    return ProbationContinuity::Lost;
}
ProbationContinuity probation_continuity() {
    const auto o = read_hcp_observation();
    return probation_continuity(o, static_cast<uint64_t>(esp_timer_get_time()));
}
bool held() { return probation_continuity() == ProbationContinuity::Held; }
bool selected() { return held() && state(c::Selected, c::Receiving); }
bool prepare_confirmation() { return held() && state(c::CommitReady, c::Probation); }
bool confirmed() { return state(c::Confirmed, c::CommitReady); }
bool cancel_selection() { return state(c::Cancelling, c::Selected); }
bool cancelled_target(uint8_t (&target)[32]) {
    const auto r = snapshot();
    if (!c::any_valid(r) || r.state != c::Cancelling || std::memcmp(r.from, elf(), 32))
        return false;
    std::memcpy(target, r.to, sizeof(target));
    return true;
}
bool retryable() { return held() && state(c::Retryable, c::Receiving); }
bool requalify(const GarageObservation& o) {
    const auto  r = snapshot();
    const auto  f = evidence();
    const auto& u = o.transport.ulp;
    if (r.magic == 0) {
        if (!c::passed(f, elf(), u.cookie) || f.scans == o.counters.scan_polls) return false;
    } else {
        const bool source_needs_proof =
            r.state == c::Failed || (r.state == c::Retryable && r.scans != o.counters.scan_polls);
        const bool original =
            source_needs_proof && (!std::memcmp(r.from, elf(), 32) ||
                                   (r.state == c::Failed && !std::memcmp(r.to, elf(), 32)));
        const bool confirmed = r.state == c::Confirmed && !std::memcmp(r.to, elf(), 32) &&
                               r.scans != o.counters.scan_polls;
        // A new same-image restart must have taken place since a failed upload.
        if ((!original && !confirmed) || !c::root_valid(r, f, contract()) || r.cookie != u.cookie ||
            (original && r.epoch == u.control_epoch))
            return false;
    }
    if (!flash_probe::retire_passed()) return false;
    hcp_ulp_ota_watermarks.upload = {};
    publish({});
    return true;
}
bool prepare_live_flash_probe(const GarageObservation& o) {
    const auto  r = snapshot();
    const auto& u = o.transport.ulp;
    if (r.magic == c::disconnected_magic) {
        const bool retirable = (r.state == c::Confirmed && !std::memcmp(r.to, elf(), 32)) ||
                               ((r.state == c::Retryable || r.state == c::Failed) &&
                                !std::memcmp(r.from, elf(), 32)) ||
                               (r.state == c::Failed && !std::memcmp(r.to, elf(), 32));
        if (!c::disconnected_valid(r) || !retirable || r.cookie != u.cookie ||
            r.epoch == u.control_epoch)
            return false;
        if (!flash_probe::available() && !flash_probe::retire_passed()) return false;
        hcp_ulp_ota_watermarks.upload = {};
        publish({});
        return true;
    }
    return flash_probe::available() || requalify(o);
}
void failed() { state(c::Failed); }
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
void reset_after_migration() {
    authorized_boot = root_accepted = disconnected_boot_flag = false;
    // A passed parent's proof cannot qualify a new LP lifetime. Failed or dirty
    // scratch evidence is deliberately retained and cannot be bypassed here.
    (void)flash_probe::retire_passed();
    publish({});
}
#endif
const char* blocked_reason() {
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
    if (!ulp_migration::motion_allowed()) return "ulp_kernel_trial_not_accepted";
#endif
    const auto r = snapshot();
    if (r.state == c::Failed) return "ulp_previous_attempt_failed";
    if (r.state == c::Cancelling) return "boot_selection_recovery_required";
    if (r.state == c::CommitReady) return "boot_confirmation_in_progress";
    if (r.state >= c::Receiving && r.state <= c::Probation) return "ulp_trial_in_progress";
    if (flash_probe::faulted()) return "ulp_evidence_or_live_continuity_missing";
    const auto o   = read_hcp_observation();
    const auto now = static_cast<uint64_t>(esp_timer_get_time());
    if (ulp::resident_intact(o, now) && ulp::bus_absent(o, now))
        return "ulp_bus_quiet_observation_incomplete";
    if (!crc_ready(o, now)) return "ulp_crc_observation_incomplete";
    return "ulp_evidence_or_live_continuity_missing";
}
int status_json(char* out, size_t cap) {
    const auto r = snapshot();
    return std::snprintf(out, cap,
                         "{\"kind\":\"retained_ulp\",\"state\":%u,\"cookie\":%u,\"nonce\":%u,"
                         "\"root_flash_nonce\":%u,\"baseline_gap_ticks\":%u,\"scan_count\":%u,"
                         "\"drive_pause_ack\":false,\"retryable\":%s}",
                         static_cast<unsigned>(r.state), static_cast<unsigned>(r.cookie),
                         static_cast<unsigned>(r.nonce), static_cast<unsigned>(r.root_nonce),
                         static_cast<unsigned>(r.gap), static_cast<unsigned>(r.scans),
                         r.state == c::Retryable ? "true" : "false");
}
} // namespace supramatic::ulp_update
