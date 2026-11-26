// SPDX-License-Identifier: AGPL-3.0-only
#include "ulp_flash_probe.hpp"
#include "logic/ulp_flash_probe.hpp"
#include "ulp/restart.hpp"
#include "diagnostics.hpp"
#include "hcp_bus_esp32.hpp"
#include "syslog.hpp"
#include "esp_app_desc.h"
#include "esp_flash.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include <atomic>
#include <cstdio>
#include <cstring>
namespace supramatic::flash_probe {
namespace {
namespace f = ulp::flash;
std::atomic<uint32_t> requested{};
std::atomic<uint32_t> expected_crc{};
std::atomic<bool>     used{}, running{};
std::atomic<bool>     fault{}, cleanup_requested{};
portMUX_TYPE          mux = portMUX_INITIALIZER_UNLOCKED;
f::Receipt            work{}, published{};
f::Transfer           transfer;
uint32_t              buffer[f::chunk / 4];
uint64_t              next_log{};
std::atomic<uint32_t> continuity_mask{};
void                  publish() {
    work.check = f::checksum(work);
    portENTER_CRITICAL(&mux);
    hcp_ulp_flash_receipt = work;
    published             = work;
    portEXIT_CRITICAL(&mux);
}
struct Driver {
    const bool                           trace           = syslog::configured();
    const uint64_t                       step_started_us = trace ? esp_timer_get_time() : 0;
    uint32_t                             point{}, slowest_kind{}, slowest_us{};
    template <class Operation> esp_err_t io(uint32_t kind, Operation operation) {
        if (!trace) return operation();
        const auto started = esp_timer_get_time();
        const auto result  = operation();
        const auto elapsed = static_cast<uint32_t>(esp_timer_get_time() - started);
        if (elapsed >= slowest_us) {
            slowest_us   = elapsed;
            slowest_kind = kind;
        }
        return result;
    }
    void failure(const f::Receipt& r, const GarageObservation& o, uint64_t now, uint32_t mask) {
        continuity_mask.store(mask);
        if (!trace) return;
        const auto& g          = o.garage;
        const auto& t          = o.transport;
        const auto& u          = t.ulp;
        uint32_t    ready_mask = 0;
        if (!o.responder_ready) ready_mask |= 1U << 0;
        if (!observation_fresh(true, o.published_us, now, bus_worker_max_age_us))
            ready_mask |= 1U << 1;
        if (!observation_fresh(g.bus_seen, g.last_bus_us, now, bus_max_age_us))
            ready_mask |= 1U << 2;
        if (!o.counters.status_polls) ready_mask |= 1U << 3;
        if (!state_fresh(g, now, bus_max_age_us) || g.state == DoorState::Unknown)
            ready_mask |= 1U << 4;
        if (!observation_fresh(g.actuator_error_valid, g.last_error_us, now, bus_max_age_us) ||
            g.actuator_error)
            ready_mask |= 1U << 5;
        if (door_moving(g.state)) ready_mask |= 1U << 6;
        if (!u.enabled || !u.verified_at_boot) ready_mask |= 1U << 7;
        if (!u.cookie || u.entries != 1 || !u.control_epoch || u.bit_cycles < 200 ||
            u.bit_cycles > 500)
            ready_mask |= 1U << 8;
        if (u.pin_faults || u.stack_faults) ready_mask |= 1U << 9;
        if (u.rx_timing_errors || u.tx_timing_errors) ready_mask |= 1U << 10;
        if (t.rx_driver_errors || t.tx_errors) ready_mask |= 1U << 11;
        if (t.rx_overflows || t.parity_errors || t.frame_errors) ready_mask |= 1U << 12;
        if (o.counters.crc_errors != expected_crc.load()) ready_mask |= 1U << 13;
        // Capture the exact rejected sample, before another core can replace it.
        // This reports evidence only: no grace period, cleanup or second attempt.
        diagnostics::print("ULP_FLASH_CONTINUITY nonce=%u mask=%u ready_mask=%u point=%u "
                           "step_us=%llu io=%u io_us=%u\n",
                           static_cast<unsigned>(r.nonce), static_cast<unsigned>(mask),
                           static_cast<unsigned>(ready_mask), static_cast<unsigned>(point),
                           static_cast<unsigned long long>(now - step_started_us),
                           static_cast<unsigned>(slowest_kind), static_cast<unsigned>(slowest_us));
        diagnostics::print("ULP_FLASH_SAMPLE now_us=%llu published_us=%llu bus_us=%llu "
                           "state_us=%llu error_us=%llu\n",
                           static_cast<unsigned long long>(now),
                           static_cast<unsigned long long>(o.published_us),
                           static_cast<unsigned long long>(g.last_bus_us),
                           static_cast<unsigned long long>(g.last_state_us),
                           static_cast<unsigned long long>(g.last_error_us));
        diagnostics::print(
            "ULP_FLASH_OWNER cookie=%u expected=%u scans=%u expected_scans=%u "
            "polls=%u previous=%u gap=%u expected_gap=%u\n",
            static_cast<unsigned>(u.cookie), static_cast<unsigned>(r.cookie),
            static_cast<unsigned>(o.counters.scan_polls), static_cast<unsigned>(r.scans),
            static_cast<unsigned>(o.counters.status_polls), static_cast<unsigned>(r.last_status),
            static_cast<unsigned>(u.max_status_gap_ticks), static_cast<unsigned>(r.gap));
        const unsigned valid = static_cast<unsigned>(g.bus_seen) |
                               (static_cast<unsigned>(g.state_valid) << 1U) |
                               (static_cast<unsigned>(g.actuator_error_valid) << 2U);
        diagnostics::print(
            "ULP_FLASH_FLAGS ready=%u valid=%u state=%u error=%u inhibited=%u "
            "epoch=%u bit_cycles=%u rx_max=%u tx_max=%u\n",
            static_cast<unsigned>(o.responder_ready), valid, static_cast<unsigned>(g.state),
            static_cast<unsigned>(g.actuator_error), static_cast<unsigned>(u.inhibited),
            static_cast<unsigned>(u.control_epoch), static_cast<unsigned>(u.bit_cycles),
            static_cast<unsigned>(u.rx_max_late), static_cast<unsigned>(u.tx_max_late));
        const auto& sampling = u.report_sampling;
        if (sampling.enabled)
            diagnostics::print("ULP_FLASH_REPORT reads=%u failures=%u streak=%u age_us=%u\n",
                               static_cast<unsigned>(sampling.reads),
                               static_cast<unsigned>(sampling.failures),
                               static_cast<unsigned>(sampling.failure_streak),
                               static_cast<unsigned>(sampling.age_us));
    }
    bool alive(f::Receipt& r) {
        const auto o   = read_hcp_observation();
        const auto now = static_cast<uint64_t>(esp_timer_get_time());
        ++point;
        uint32_t mask = 0;
        if (!ulp::restart_ready(o, now, expected_crc.load())) mask |= 1U << 0;
        if (!o.transport.ulp.inhibited) mask |= 1U << 1;
        if (o.transport.ulp.cookie != r.cookie) mask |= 1U << 2;
        if (o.counters.scan_polls != r.scans) mask |= 1U << 3;
        if (o.counters.status_polls < r.last_status) mask |= 1U << 4;
        if (o.transport.ulp.max_status_gap_ticks != r.gap) mask |= 1U << 5;
        if (o.counters.malformed_frames) mask |= 1U << 6;
        if (o.counters.exceptions) mask |= 1U << 7;
        if (o.counters.output_too_small) mask |= 1U << 8;
        if (o.transport.ulp.rx_max_late >= o.transport.ulp.bit_cycles / 3) mask |= 1U << 9;
        if (o.transport.ulp.tx_max_late >= o.transport.ulp.bit_cycles / 3) mask |= 1U << 10;
        if (mask) {
            failure(r, o, now, mask);
            return false;
        }
        r.last_status = o.counters.status_polls;
        return true;
    }
    bool layout() {
        uint32_t configured = 0, physical = 0;
        if (esp_flash_get_size(nullptr, &configured) != ESP_OK ||
            esp_flash_get_physical_size(nullptr, &physical) != ESP_OK ||
            configured != f::start + f::bytes || physical != configured)
            return false;
        auto it  = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
        bool any = false;
        while (it) {
            const auto* p = esp_partition_get(it);
            if (!p || p->address >= f::start || p->size > f::start - p->address) {
                esp_partition_iterator_release(it);
                return false;
            }
            any = true;
            it  = esp_partition_next(it);
        }
        return any;
    }
    bool read(uint32_t offset) {
        return offset <= f::bytes - f::chunk && offset % f::chunk == 0 &&
               io(1, [&] {
                   return esp_flash_read(nullptr, buffer, f::start + offset, f::chunk);
               }) == ESP_OK;
    }
    f::Readback check_erased(uint32_t offset) {
        if (!read(offset)) return f::Readback::Failed;
        for (uint32_t word : buffer)
            if (word != UINT32_MAX) return f::Readback::Occupied;
        return f::Readback::Erased;
    }
    bool write(f::Receipt& r) {
        if (r.offset > f::bytes - f::chunk || r.offset % f::chunk || r.pass >= f::passes)
            return false;
        for (unsigned i = 0; i < f::chunk / 4; ++i)
            buffer[i] = f::pattern(r.nonce, r.pass, r.offset + i * 4U);
        if (io(2, [&] {
                return esp_flash_write(nullptr, buffer, f::start + r.offset, f::chunk);
            }) != ESP_OK)
            return false;
        r.written += f::chunk;
        if (!read(r.offset)) return false;
        for (unsigned i = 0; i < f::chunk / 4; ++i)
            if (buffer[i] != f::pattern(r.nonce, r.pass, r.offset + i * 4U)) return false;
        r.verified += f::chunk;
        return true;
    }
    bool erase(f::Receipt& r) {
        if (r.offset > f::bytes - f::sector || r.offset % f::sector ||
            io(3, [&] {
                return esp_flash_erase_region(nullptr, f::start + r.offset, f::sector);
            }) != ESP_OK)
            return false;
        r.erased += f::sector;
        for (uint32_t i = 0; i < f::sector; i += f::chunk)
            if (check_erased(r.offset + i) != f::Readback::Erased) return false;
        return true;
    }
};
} // namespace
void initialize(const uint8_t* inherited_root) {
    requested.store(0);
    running.store(false);
    transfer = {};
    next_log = 0;
    continuity_mask.store(0);
    work = hcp_ulp_flash_receipt;
    // Only the separately verified OTA transaction can retain a parent's passed
    // proof. It remains bound to that parent ELF, never relabelled as a new test.
    if (!inherited_root || !f::valid(work) || work.state != f::Passed || work.error ||
        !std::memcmp(work.elf, esp_app_get_description()->app_elf_sha256, 32) ||
        std::memcmp(work.elf, inherited_root, 32))
        f::recover(work, esp_reset_reason() == ESP_RST_POWERON,
                   esp_app_get_description()->app_elf_sha256);
    used.store(work.state != f::Idle);
    fault.store(work.state == f::Failed);
    publish();
}
void evidence(ulp::flash::Receipt& output) {
    portENTER_CRITICAL(&mux);
    output = published;
    portEXIT_CRITICAL(&mux);
}
bool available() { return !used.load(); }
bool retire_passed() {
    if (running.load() || requested.load()) return false;
    f::Receipt old{};
    evidence(old);
    if (old.magic && (!f::valid(old) || old.state != f::Passed || old.error || !old.restored))
        return false;
    work     = {};
    transfer = {};
    used.store(false);
    publish();
    return true;
}
bool busy() { return running.load(); }
bool faulted() { return fault.load(); }
bool queue(uint32_t nonce, uint32_t crc_count, bool recover) {
    if (!nonce) return false;
    bool expected = false;
    if (recover) {
        f::Receipt old{};
        evidence(old);
        if (running.load() || !f::recoverable(old) || nonce == old.nonce) return false;
    } else if (!used.compare_exchange_strong(expected, true)) {
        return false;
    }
    expected_crc.store(crc_count);
    cleanup_requested.store(recover);
    requested.store(nonce);
    // The owner must see the complete request before it can execute a poll.
    running.store(true);
    return true;
}
unsigned poll() {
    if (!running.load()) return 0;
    const uint32_t nonce = requested.exchange(0);
    if (nonce) {
        transfer = {};
        next_log = 0;
        continuity_mask.store(0);
        const auto o       = read_hcp_observation();
        work               = {};
        work.magic         = 0x55465031;
        work.state         = cleanup_requested.exchange(false) ? f::Cleaning : f::Checking;
        work.nonce         = nonce;
        work.cookie        = o.transport.ulp.cookie;
        work.gap           = o.transport.ulp.max_status_gap_ticks;
        work.status_before = work.last_status = o.counters.status_polls;
        work.scans                            = o.counters.scan_polls;
        std::memcpy(work.elf, esp_app_get_description()->app_elf_sha256, sizeof(work.elf));
        publish();
    }
    if (!running.load()) return 0;
    Driver driver;
    transfer.step(work, esp_timer_get_time() / 1000, driver);
    publish();
    const auto now = static_cast<uint64_t>(esp_timer_get_time()) / 1000;
    if (now >= next_log || !f::active(work)) {
        next_log = now + 1000;
        diagnostics::print(
            "ULP_FLASH nonce=%u state=%u pass=%u written=%u verified=%u erased=%u error=%u\n",
            static_cast<unsigned>(work.nonce), static_cast<unsigned>(work.state),
            static_cast<unsigned>(work.pass), static_cast<unsigned>(work.written),
            static_cast<unsigned>(work.verified), static_cast<unsigned>(work.erased),
            static_cast<unsigned>(work.error));
    }
    if (f::active(work)) return 0;
    fault.store(work.state == f::Failed);
    running.store(false);
    return work.state == f::Passed ? 1 : 2;
}
int status_json(char* out, size_t cap) {
    f::Receipt r;
    portENTER_CRITICAL(&mux);
    r = published;
    portEXIT_CRITICAL(&mux);
    return std::snprintf(
        out, cap,
        "{\"nonce\":%u,\"cookie\":%u,\"state\":%u,\"error\":%u,\"written\":%u,\"verified\":%u,"
        "\"erased\":%u,\"restored\":%s,\"pass\":%u,\"status_before\":%u,\"status_after\":%u,"
        "\"gap_ticks\":%u,\"scratch_start\":7864320,\"scratch_bytes\":524288,\"ota_enabled\":"
        "false,\"continuity_mask\":%u,\"recoverable\":%s}",
        static_cast<unsigned>(r.nonce), static_cast<unsigned>(r.cookie),
        static_cast<unsigned>(r.state), static_cast<unsigned>(r.error),
        static_cast<unsigned>(r.written), static_cast<unsigned>(r.verified),
        static_cast<unsigned>(r.erased), r.restored ? "true" : "false",
        static_cast<unsigned>(r.pass), static_cast<unsigned>(r.status_before),
        static_cast<unsigned>(r.last_status), static_cast<unsigned>(r.gap),
        static_cast<unsigned>(continuity_mask.load()), f::recoverable(r) ? "true" : "false");
}
} // namespace supramatic::flash_probe
