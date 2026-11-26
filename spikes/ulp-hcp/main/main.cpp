// SPDX-License-Identifier: AGPL-3.0-only
// USB-only feasibility supervisor. Never initializes NVS, network, HAP or an OTA receiver.
#include "shared/probe.h"
#include "ulp_probe.h"
#include "ulp_riscv.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_private/rtc_clk.h"
#include "soc/rtc.h"
#include "soc/sens_reg.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "../../../main/board_profile.hpp"
#include <cstdio>
#include <cstddef>
#include <cstring>
#include "shared/owner_state.h"
#include "shared/scratch_test.h"
#include "owner_contract.h"
#include "mbedtls/sha256.h"
#include "esp_flash.h"
#include "esp_partition.h"

static_assert(supramatic::board::rx_gpio == POC_RX_GPIO &&
              supramatic::board::tx_gpio == POC_TX_GPIO);
static_assert(sizeof(poc_shared) < 1152);
extern const uint8_t binary_start[] asm("_binary_ulp_probe_bin_start");
extern const uint8_t binary_end[] asm("_binary_ulp_probe_bin_end");
namespace {
using Guard = poc_owner_state;
RTC_NOINIT_ATTR Guard    guard;
extern "C" const uint8_t poc_owner_identity[64] = POC_OWNER_IDENTITY_BYTES;
char                     mac_text[18], elf_text[65];
bool                     owner_verified;
volatile poc_shared&     channel() { return *reinterpret_cast<volatile poc_shared*>(&ulp_shared); }
void                     retain() {
    guard.check = poc_owner_checksum(guard);
    __sync_synchronize();
}
bool valid_guard() {
    return owner_verified && poc_owner_valid(guard, poc_owner_identity) &&
           guard.generation == POC_GENERATION &&
           std::memcmp(guard.elf, esp_app_get_description()->app_elf_sha256, 32) == 0;
}
bool verify_owner_code() {
    if (binary_end - binary_start != POC_EXPECTED_ULP_BYTES ||
        reinterpret_cast<uintptr_t>(&ulp_shared) != 0x50000000U + POC_EXPECTED_SHARED_OFFSET ||
        sizeof(poc_shared) != POC_EXPECTED_SHARED_BYTES)
        return false;
    mbedtls_sha256_context hash;
    mbedtls_sha256_init(&hash);
    int result = mbedtls_sha256_starts(&hash, 0);
    // The whole initialized ULP image is read-only, checked from the actual ELF.
    // Yield between aligned reads to bound contention with the running bit loop.
    const auto* rtc = reinterpret_cast<volatile const uint32_t*>(0x50000000U);
    for (unsigned i = 0; !result && i < POC_EXPECTED_ULP_BYTES / 4; ++i) {
        const uint32_t word = rtc[i];
        result = mbedtls_sha256_update(&hash, reinterpret_cast<const uint8_t*>(&word), 4);
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    uint8_t digest[32];
    if (!result) result = mbedtls_sha256_finish(&hash, digest);
    mbedtls_sha256_free(&hash);
    return !result && !std::memcmp(digest, poc_owner_identity + 32, 32);
}
bool snapshot(poc_report& out) {
    auto& c = channel();
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        const uint32_t seq = c.report.sequence;
        if (seq & 1U) continue;
        __sync_synchronize();
        auto*       dst = reinterpret_cast<uint32_t*>(&out);
        const auto* src = reinterpret_cast<volatile uint32_t*>(&c.report);
        for (unsigned i = 0; i < sizeof(out) / 4; ++i) dst[i] = src[i];
        __sync_synchronize();
        if (seq == c.report.sequence && !(seq & 1U)) return true;
    }
    return false;
}
struct CrcCache {
    bool     ready;
    uint32_t bytes, residue;
    char     hex[513];
} first_crc, first_startup;
struct RxCache {
    bool         ready;
    poc_rx_trace trace;
} first_crc_rx, first_startup_rx;
void cache_rx(RxCache& cached, const volatile poc_rx_trace& source) {
    if (cached.ready || source.sequence != 2) return;
    __sync_synchronize();
    poc_rx_trace trace{};
    auto*        dst = reinterpret_cast<uint32_t*>(&trace);
    const auto*  src = reinterpret_cast<const volatile uint32_t*>(&source);
    for (unsigned i = 0; i < sizeof(trace) / 4; ++i) dst[i] = src[i];
    __sync_synchronize();
    if (source.sequence != 2 || trace.bytes < 4 || trace.bytes > 256 ||
        trace.captured != (trace.bytes < POC_TRACE_STARTS ? trace.bytes : POC_TRACE_STARTS))
        return;
    cached.trace = trace;
    cached.ready = true;
}
void cache_trace(CrcCache& cached, const volatile poc_crc_trace& trace) {
    if (cached.ready) return;
    if (trace.sequence != 2) return;
    __sync_synchronize();
    const uint32_t bytes = trace.bytes, residue = trace.residue;
    if (bytes < 4 || bytes > 256) return;
    uint32_t words[64]{};
    for (unsigned i = 0; i < (bytes + 3) / 4; ++i) words[i] = trace.words[i];
    __sync_synchronize();
    if (trace.sequence != 2) return;
    for (unsigned i = 0; i < bytes; ++i)
        std::snprintf(cached.hex + 2 * i, 3, "%02x",
                      static_cast<unsigned>((words[i / 4] >> (8 * (i % 4))) & 255U));
    cached.bytes   = bytes;
    cached.residue = residue;
    cached.ready   = true;
}
void print_rx(const char* name, const RxCache& cached) {
    if (!cached.ready) {
        std::printf(",\"%s\":null", name);
        return;
    }
    const auto& t = cached.trace;
    std::printf(",\"%s\":{\"bytes\":%u,\"captured\":%u,\"frame_index\":%u,"
                "\"rtu_before\":%u,\"bit_cycles\":%u,\"gap_cycles\":%u,"
                "\"classified_cycle\":%u,\"starts\":[",
                name, static_cast<unsigned>(t.bytes), static_cast<unsigned>(t.captured),
                static_cast<unsigned>(t.frame_index), static_cast<unsigned>(t.rtu_before),
                static_cast<unsigned>(t.bit_cycles), static_cast<unsigned>(t.gap_cycles),
                static_cast<unsigned>(t.classified_cycle));
    for (unsigned i = 0; i < t.captured; ++i)
        std::printf("%s%u", i ? "," : "", static_cast<unsigned>(t.starts[i]));
    std::printf("]}");
}
void print_restart_snapshot(const poc_restart_snapshot& s) {
    std::printf("{\"magic\":%u,\"cookie\":%u,\"entries\":%u,\"samples\":%u,"
                "\"rtc_ticks\":%u,\"max_rtc_gap\":%u,\"pin_faults\":%u,"
                "\"stack_faults\":%u,\"hcp_enabled\":%u}",
                static_cast<unsigned>(s.magic), static_cast<unsigned>(s.cookie),
                static_cast<unsigned>(s.entries), static_cast<unsigned>(s.samples),
                static_cast<unsigned>(s.rtc_ticks), static_cast<unsigned>(s.max_rtc_gap),
                static_cast<unsigned>(s.pin_faults), static_cast<unsigned>(s.stack_faults),
                static_cast<unsigned>(s.hcp_enabled));
}
void print(const char* event, const poc_restart_receipt* receipt = nullptr, bool sealed = false) {
    // Copy the immutable fault payload once; do not reread 256 RTC bytes per log.
    if (valid_guard()) {
        cache_trace(first_crc, channel().first_crc);
        cache_trace(first_startup, channel().first_startup);
        cache_rx(first_crc_rx, channel().first_crc_rx);
        cache_rx(first_startup_rx, channel().first_startup_rx);
    }
    poc_report r{};
    const bool ok = snapshot(r);
    std::printf(
        "ULP_POC {\"schema\":1,\"event\":\"%s\",\"board\":\"atoms3_lite_a131\","
        "\"mac\":\"%s\",\"elf\":\"%s\",\"ota_enabled\":false,\"snapshot_ok\":%s,"
        "\"reset_reason\":%u,\"phase\":%u,\"completed\":%u,\"failures\":%u,"
        "\"restart_receipt_schema\":1,\"trial_nonce\":%u,"
        "\"cookie\":%u,\"entries\":%u,\"samples\":%u,\"cycles\":%u,\"rtc_ticks\":%u,"
        "\"max_rtc_gap\":%u,\"gap_limit\":%u,\"pin_faults\":%u,\"stack_faults\":%u,\"bit_"
        "cycles\":%u,"
        "\"hcp_enabled\":%u,\"rx_bytes\":%u,\"frames\":%u,\"broadcasts\":%u,"
        "\"polls\":%u,\"replies\":%u,\"crc_errors\":%u,\"malformed\":%u,"
        "\"overflows\":%u,\"parity_errors\":%u,\"framing_errors\":%u,"
        "\"timing_errors\":%u,\"max_late_cycles\":%u,\"hcp_max_gap_ticks\":%u,"
        "\"timing_measurement\":\"post_io\",\"rx_timing_errors\":%u,\"tx_timing_errors\":%u,"
        "\"rx_max_late_cycles\":%u,\"tx_max_late_cycles\":%u,"
        "\"mailbox_seq\":%u,\"ulp_state\":%u,\"ulp_debug\":%u,"
        "\"foreign_frames\":%u,\"unsupported_frames\":%u,\"rx_diag\":%u,"
        "\"scan_replies\":%u,\"status_replies\":%u,\"gap_epoch\":%u,"
        "\"startup_frames\":%u,\"rtu_started\":%u,\"startup_integrity_verified\":false,"
        "\"first_startup_hex\":\"%s\",\"first_startup_modbus_residue\":%u,"
        "\"first_crc_bytes\":%u,\"first_crc_residue\":%u,\"first_crc_hex\":\"%s\"",
        event, mac_text, elf_text, ok ? "true" : "false", static_cast<unsigned>(esp_reset_reason()),
        static_cast<unsigned>(guard.phase), static_cast<unsigned>(guard.completed),
        static_cast<unsigned>(guard.failures), static_cast<unsigned>(guard.trial_nonce),
        static_cast<unsigned>(r.cookie), static_cast<unsigned>(r.entries),
        static_cast<unsigned>(r.samples), static_cast<unsigned>(r.cycles),
        static_cast<unsigned>(r.rtc_ticks), static_cast<unsigned>(r.max_rtc_gap),
        static_cast<unsigned>(guard.gap_limit), static_cast<unsigned>(r.pin_faults),
        static_cast<unsigned>(r.stack_faults), static_cast<unsigned>(guard.bit_cycles),
        static_cast<unsigned>(r.hcp_enabled), static_cast<unsigned>(r.rx_bytes),
        static_cast<unsigned>(r.frames), static_cast<unsigned>(r.broadcasts),
        static_cast<unsigned>(r.polls), static_cast<unsigned>(r.replies),
        static_cast<unsigned>(r.crc_errors), static_cast<unsigned>(r.malformed),
        static_cast<unsigned>(r.overflows), static_cast<unsigned>(r.parity_errors),
        static_cast<unsigned>(r.framing_errors), static_cast<unsigned>(r.timing_errors),
        static_cast<unsigned>(r.max_late_cycles), static_cast<unsigned>(r.hcp_max_gap_ticks),
        static_cast<unsigned>(r.rx_timing_errors), static_cast<unsigned>(r.tx_timing_errors),
        static_cast<unsigned>(r.rx_max_late_cycles), static_cast<unsigned>(r.tx_max_late_cycles),
        static_cast<unsigned>(channel().report.sequence),
        static_cast<unsigned>(REG_READ(SENS_SAR_COCPU_STATE_REG)),
        static_cast<unsigned>(REG_READ(SENS_SAR_COCPU_DEBUG_REG)),
        static_cast<unsigned>(r.foreign_frames), static_cast<unsigned>(r.unsupported_frames),
        static_cast<unsigned>(channel().rx_diag), static_cast<unsigned>(r.scan_replies),
        static_cast<unsigned>(r.status_replies), static_cast<unsigned>(r.gap_epoch),
        static_cast<unsigned>(r.startup_frames), static_cast<unsigned>(r.rtu_started),
        first_startup.hex, static_cast<unsigned>(first_startup.residue),
        static_cast<unsigned>(first_crc.bytes), static_cast<unsigned>(first_crc.residue),
        first_crc.hex);
    print_rx("first_crc_rx", first_crc_rx);
    print_rx("first_startup_rx", first_startup_rx);
    if (receipt) {
        std::printf(",\"receipt_sealed\":%s,\"restart_receipt\":{\"nonce\":%u,\"index\":%u,"
                    "\"reset_reason\":%u,\"pass\":%u,\"before\":",
                    sealed ? "true" : "false", static_cast<unsigned>(receipt->nonce),
                    static_cast<unsigned>(receipt->index),
                    static_cast<unsigned>(receipt->reset_reason),
                    static_cast<unsigned>(receipt->pass));
        print_restart_snapshot(receipt->before);
        std::printf(",\"after\":");
        print_restart_snapshot(receipt->after);
        std::printf("}");
    }
    std::printf(",\"owner_schema\":%u,\"owner_ready\":%s,\"generation\":%u,\"contract\":\"",
                POC_OWNER_SCHEMA, valid_guard() ? "true" : "false", POC_GENERATION);
    for (unsigned i = 0; i < 32; ++i) std::printf("%02x", poc_owner_identity[i]);
    std::printf(
        "\",\"handoff\":{\"nonce\":%u,\"pending\":%u,\"pass\":%u,\"generation\":%u,\"from\":\"",
        static_cast<unsigned>(guard.handoff.nonce), static_cast<unsigned>(guard.handoff.pending),
        static_cast<unsigned>(guard.handoff.pass), static_cast<unsigned>(guard.handoff.generation));
    for (uint8_t byte : guard.handoff.from_elf) std::printf("%02x", byte);
    std::printf("\",\"to\":\"");
    for (uint8_t byte : guard.handoff.to_elf) std::printf("%02x", byte);
    std::printf("\",\"before\":");
    print_restart_snapshot(guard.handoff.before);
    std::printf(",\"after\":");
    print_restart_snapshot(guard.handoff.after);
    std::printf(
        "},\"scratch\":{\"nonce\":%u,\"state\":%u,\"written\":%u,\"verified\":%u,"
        "\"erased\":%u,\"restored\":%u}}\n",
        static_cast<unsigned>(guard.scratch.nonce), static_cast<unsigned>(guard.scratch.state),
        static_cast<unsigned>(guard.scratch.written), static_cast<unsigned>(guard.scratch.verified),
        static_cast<unsigned>(guard.scratch.erased), static_cast<unsigned>(guard.scratch.restored));
    std::fflush(stdout);
}
bool calibrate() {
    poc_report a{}, b{};
    const auto begin = esp_timer_get_time();
    if (!snapshot(a)) return false;
    vTaskDelay(pdMS_TO_TICKS(250));
    if (!snapshot(b)) return false;
    const auto     elapsed = esp_timer_get_time() - begin;
    const uint64_t hz      = static_cast<uint64_t>(b.cycles - a.cycles) * 1000000U / elapsed;
    if (hz < 12000000 || hz > 24000000) return false;
    guard.bit_cycles     = static_cast<uint32_t>((hz + 28800) / 57600);
    channel().bit_cycles = guard.bit_cycles;
    channel().gap_cycles = static_cast<uint32_t>(hz * 1750 / 1000000);
    retain();
    return true;
}
void next_restart() {
    print("rebooting");
    vTaskDelay(pdMS_TO_TICKS(2000));
    if (!snapshot(guard.before)) {
        guard.phase = Failed;
        ++guard.failures;
        retain();
        print("failed");
        return;
    }
    guard.pending = 1;
    retain();
    esp_restart();
}
bool nonce_command(const char* text, const char* prefix, uint32_t& nonce) {
    const size_t n = std::strlen(prefix);
    if (std::strlen(text) != n + 8 || std::memcmp(text, prefix, n)) return false;
    char normalized[17] = "survive ";
    std::memcpy(normalized + 8, text + n, 8);
    return poc_restart_nonce(normalized, &nonce);
}
bool hex_digest(const char* text, uint8_t* out) {
    if (std::strlen(text) != 64) return false;
    for (unsigned i = 0; i < 32; ++i) {
        unsigned v = 0;
        for (unsigned j = 0; j < 2; ++j) {
            const unsigned c = static_cast<unsigned char>(text[2 * i + j]);
            if (c >= '0' && c <= '9')
                v = (v << 4U) | (c - '0');
            else if (c >= 'a' && c <= 'f')
                v = (v << 4U) | (c - 'a' + 10);
            else
                return false;
        }
        out[i] = static_cast<uint8_t>(v);
    }
    return true;
}
bool initialize_owner(const char* text) {
    // This diagnostic command is sent only by a MAC-bound runner with E4 off.
    uint32_t nonce;
    if (std::strlen(text) != 20 || std::strcmp(text + 13, " E4_OFF")) return false;
    char request[14]{};
    std::memcpy(request, text, 13);
    if (!nonce_command(request, "init ", nonce)) return false;
    if (valid_guard()) {
        print("command_rejected");
        return true;
    }
    ulp_riscv_timer_stop();
    ulp_riscv_reset();
    ESP_ERROR_CHECK(ulp_riscv_load_binary(binary_start, binary_end - binary_start));
    guard             = {};
    guard.magic       = POC_OWNER_MAGIC;
    guard.schema      = POC_OWNER_SCHEMA;
    guard.cookie      = esp_random() | 1U;
    guard.generation  = POC_GENERATION;
    guard.trial_nonce = nonce;
    guard.gap_limit   = (rtc_clk_slow_freq_get_hz() * 2U + 999U) / 1000U;
    std::memcpy(guard.contract, poc_owner_identity, 32);
    std::memcpy(guard.elf, esp_app_get_description()->app_elf_sha256, 32);
    channel().cookie = guard.cookie;
    retain();
    ESP_ERROR_CHECK(ulp_riscv_run());
    vTaskDelay(pdMS_TO_TICKS(100));
    owner_verified = verify_owner_code();
    print(valid_guard() ? "owner_initialized" : "owner_blocked");
    return true;
}
uint32_t scratch_buffer[POC_SCRATCH_CHUNK / 4], scratch_readback[POC_SCRATCH_CHUNK / 4];
bool     scratch_layout() {
    uint32_t configured = 0, physical = 0;
    if (esp_flash_get_size(nullptr, &configured) != ESP_OK ||
        esp_flash_get_physical_size(nullptr, &physical) != ESP_OK || configured != 0x800000 ||
        physical != configured)
        return false;
    auto it  = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
    bool any = false;
    while (it) {
        const auto* p = esp_partition_get(it);
        if (!p || p->address >= POC_SCRATCH_START || p->size > POC_SCRATCH_START - p->address) {
            esp_partition_iterator_release(it);
            return false;
        }
        any = true;
        it  = esp_partition_next(it);
    }
    return any;
}
bool scratch_read(uint32_t offset) {
    return offset <= POC_SCRATCH_SIZE - POC_SCRATCH_CHUNK &&
           esp_flash_read(nullptr, scratch_readback, POC_SCRATCH_START + offset,
                          POC_SCRATCH_CHUNK) == ESP_OK;
}
bool scratch_erased() {
    for (uint32_t offset = 0; offset < POC_SCRATCH_SIZE; offset += POC_SCRATCH_CHUNK) {
        if (!scratch_read(offset)) return false;
        for (uint32_t word : scratch_readback)
            if (word != UINT32_MAX) return false;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return true;
}
bool scratch_progress(poc_scratch& proof, poc_report& previous, int64_t& seen) {
    poc_report current{};
    if (!valid_guard() || !snapshot(current) ||
        !poc_hcp_continuity(proof.before, current, guard.cookie, guard.gap_limit))
        return false;
    if (current.status_replies > previous.status_replies) seen = esp_timer_get_time();
    previous    = current;
    proof.after = current;
    return esp_timer_get_time() - seen < 2000000;
}
struct ScratchDriver {
    poc_report previous;
    int64_t    seen;
    bool       publish(const poc_scratch& proof) {
        if (!valid_guard()) return false;
        guard.scratch = proof;
        retain();
        print("scratch_progress");
        return true;
    }
    bool     layout_erased() { return scratch_layout() && scratch_erased(); }
    bool     alive(poc_scratch& proof) { return scratch_progress(proof, previous, seen); }
    unsigned write_chunk(uint32_t nonce, unsigned pass, uint32_t offset) {
        if (offset > POC_SCRATCH_SIZE - POC_SCRATCH_CHUNK || offset % POC_SCRATCH_CHUNK) return 0;
        for (unsigned i = 0; i < POC_SCRATCH_CHUNK / 4; ++i)
            scratch_buffer[i] = nonce ^ (pass * 0x9e3779b9U) ^ (offset + i * 4U);
        if (esp_flash_write(nullptr, scratch_buffer, POC_SCRATCH_START + offset,
                            POC_SCRATCH_CHUNK) != ESP_OK)
            return 0;
        return scratch_read(offset) &&
                       !std::memcmp(scratch_buffer, scratch_readback, POC_SCRATCH_CHUNK)
                   ? 2
                   : 1;
    }
    unsigned erase_chunk(uint32_t offset) {
        if (offset > POC_SCRATCH_SIZE - POC_SCRATCH_CHUNK || offset % POC_SCRATCH_CHUNK ||
            esp_flash_erase_region(nullptr, POC_SCRATCH_START + offset, POC_SCRATCH_CHUNK) !=
                ESP_OK)
            return 0;
        if (!scratch_read(offset)) return 1;
        for (uint32_t word : scratch_readback)
            if (word != UINT32_MAX) return 1;
        return 2;
    }
    void yield() { vTaskDelay(pdMS_TO_TICKS(1)); }
    bool is_erased() { return scratch_erased(); }
    bool observe(poc_scratch& proof) {
        const poc_report end      = proof.after;
        const auto       deadline = esp_timer_get_time() + 35000000;
        while (esp_timer_get_time() < deadline) {
            vTaskDelay(pdMS_TO_TICKS(100));
            if (!alive(proof)) return false;
        }
        return proof.after.status_replies - end.status_replies >= 100;
    }
};
bool scratch_run(poc_scratch& proof) {
    ScratchDriver driver{proof.after, esp_timer_get_time()};
    return poc_scratch_transfer(proof, driver);
}
bool extra_command(const char* text, const poc_report& r) {
    uint32_t nonce;
    if (std::strncmp(text, "handoff ", 8) == 0) {
        // Fixed generation A -> B. Host verifies both signatures before preparing.
        uint8_t target[32];
        char    prefix[17]{};
        std::memcpy(prefix, text, std::strlen(text) < 16 ? std::strlen(text) : 16);
        if (std::strlen(text) != 81 || text[16] != ' ' ||
            !nonce_command(prefix, "handoff ", nonce) || !hex_digest(text + 17, target) ||
            POC_GENERATION != 1 || r.hcp_enabled || guard.phase != Passed ||
            !poc_restart_set_valid(guard.receipts, guard.trial_nonce, guard.cookie,
                                   guard.gap_limit) ||
            r.cookie != guard.cookie || r.entries != 1 || r.pin_faults || r.stack_faults ||
            r.max_rtc_gap > guard.gap_limit || !std::memcmp(target, guard.elf, 32)) {
            print("command_rejected");
            return true;
        }
        guard.handoff            = {};
        guard.handoff.nonce      = nonce;
        guard.handoff.pending    = 1;
        guard.handoff.generation = 2;
        std::memcpy(guard.handoff.from_elf, guard.elf, 32);
        std::memcpy(guard.handoff.to_elf, target, 32);
        guard.handoff.before = poc_restart_take(&r);
        retain();
        print("handoff_prepared");
        return true;
    }
    if (nonce_command(text, "scratch_prepare ", nonce)) {
        if (guard.phase != Hcp || guard.scratch.state || !poc_hcp_clean(r, guard.cookie) ||
            !r.hcp_max_gap_ticks || r.status_replies < 100 ||
            !poc_restart_set_valid(guard.receipts, guard.trial_nonce, guard.cookie,
                                   guard.gap_limit)) {
            print("command_rejected");
            return true;
        }
        guard.scratch.nonce  = nonce;
        guard.scratch.state  = 1;
        guard.scratch.before = r;
        retain();
        print("scratch_prepared");
        return true;
    }
    if (nonce_command(text, "scratch ", nonce)) {
        if (guard.phase != Hcp || guard.scratch.state != 1 || guard.scratch.nonce != nonce ||
            !poc_hcp_continuity(guard.scratch.before, r, guard.cookie, guard.gap_limit) ||
            r.status_replies - guard.scratch.before.status_replies < 100) {
            print("command_rejected");
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
        poc_report fresh{};
        if (!snapshot(fresh) || fresh.status_replies <= r.status_replies ||
            !poc_hcp_continuity(guard.scratch.before, fresh, guard.cookie, guard.gap_limit)) {
            guard.scratch.state = 4;
            retain();
            print("scratch_fail");
            return true;
        }
        guard.scratch.after = fresh;
        retain();
        print("scratch_started");
        auto       working  = guard.scratch;
        const bool pass     = scratch_run(working);
        guard.scratch       = working;
        guard.scratch.state = pass ? 3 : 4;
        retain();
        print(pass ? "scratch_pass" : "scratch_fail");
        return true;
    }
    return false;
}

void command(const char* text) {
    if (std::strcmp(text, "status") == 0) {
        print("status");
        return;
    }
    if (initialize_owner(text)) return;
    if (!valid_guard() || guard.phase == Failed) {
        print("owner_blocked");
        return;
    }
    poc_report r{};
    if (!snapshot(r)) {
        print("snapshot_failed");
        return;
    }
    if (std::strcmp(text, "proof") == 0 && !r.hcp_enabled && guard.phase != Running &&
        valid_guard()) {
        for (unsigned i = 0; i < POC_REQUIRED_RESTARTS; ++i)
            if (guard.receipts[i].index) print("restart_receipt", &guard.receipts[i], true);
        print("proof_end");
        return;
    }
    uint32_t nonce;
    if (extra_command(text, r)) return;
    if (poc_restart_nonce(text, &nonce) && !r.hcp_enabled && !guard.handoff.pending) {
        guard.trial_nonce = nonce;
        std::memset(guard.receipts, 0, sizeof(guard.receipts));
        guard.completed = guard.failures = 0;
        guard.phase                      = Running;
        guard.gap_limit                  = (rtc_clk_slow_freq_get_hz() * 2U + 999U) / 1000U;
        retain();
        next_restart();
        return;
    }
    if (std::strcmp(text, "hcp") == 0 && guard.phase == Passed &&
        poc_restart_set_valid(guard.receipts, guard.trial_nonce, guard.cookie, guard.gap_limit) &&
        poc_can_arm(guard.completed, guard.failures, &r) && r.cookie == guard.cookie &&
        r.max_rtc_gap <= guard.gap_limit && calibrate()) {
        channel().arm_token = guard.cookie ^ POC_ARM;
        guard.phase         = Hcp;
        retain();
        print("hcp_armed");
        return;
    }
    if (std::strcmp(text, "reboot") == 0 && guard.phase == Hcp && r.hcp_enabled) {
        print("hcp_rebooting");
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }
    print("command_rejected");
}
} // namespace
extern "C" void app_main() {
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    std::snprintf(mac_text, sizeof(mac_text), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1],
                  mac[2], mac[3], mac[4], mac[5]);
    for (unsigned i = 0; i < 32; ++i)
        std::snprintf(elf_text + 2 * i, 3, "%02x", esp_app_get_description()->app_elf_sha256[i]);
    owner_verified = poc_owner_valid(guard, poc_owner_identity) && verify_owner_code();
    poc_report current{};
    // Never reload an unknown/incompatible retained owner on a warm boot.
    if (owner_verified && std::memcmp(guard.elf, esp_app_get_description()->app_elf_sha256, 32)) {
        const bool ticket =
            guard.generation + 1U == POC_GENERATION &&
            poc_handoff_valid(guard.handoff, guard.elf, esp_app_get_description()->app_elf_sha256,
                              POC_GENERATION);
        const bool pass =
            ticket && snapshot(current) &&
            poc_handoff_survived(guard.handoff.before, poc_restart_take(&current), guard.cookie,
                                 guard.gap_limit, rtc_clk_slow_freq_get_hz()) &&
            (esp_reset_reason() == ESP_RST_SW || esp_reset_reason() == ESP_RST_USB);
        if (ticket) {
            guard.handoff.after   = poc_restart_take(&current);
            guard.handoff.pending = 0;
            guard.handoff.pass    = pass;
            guard.phase           = pass ? Idle : Failed;
            guard.completed = guard.failures = guard.pending = guard.trial_nonce = 0;
            std::memset(guard.receipts, 0, sizeof(guard.receipts));
            if (pass) {
                guard.generation = POC_GENERATION;
                std::memcpy(guard.elf, esp_app_get_description()->app_elf_sha256, 32);
            }
            retain();
        }
        print(pass ? "handoff_pass" : "owner_blocked");
    }
    if (!valid_guard()) {
        print("owner_uninitialized");
    } else if (guard.phase == Running) {
        // The ULP must also run while the restarted main CPU deliberately waits.
        vTaskDelay(pdMS_TO_TICKS(5000));
        const bool pass = guard.pending && esp_reset_reason() == ESP_RST_SW && snapshot(current) &&
                          poc_survived(&guard.before, &current, guard.cookie, guard.gap_limit);
        const unsigned index = guard.completed;
        if (index < POC_REQUIRED_RESTARTS) {
            auto& receipt        = guard.receipts[index];
            receipt.nonce        = guard.trial_nonce;
            receipt.index        = index + 1;
            receipt.reset_reason = esp_reset_reason();
            receipt.pass         = pass;
            receipt.before       = poc_restart_take(&guard.before);
            receipt.after        = poc_restart_take(&current);
        }
        guard.pending = 0;
        if (pass)
            ++guard.completed;
        else {
            ++guard.failures;
            guard.phase = Failed;
        }
        if (pass && guard.completed == POC_REQUIRED_RESTARTS) guard.phase = Passed;
        retain();
        print(pass ? "restart_pass" : "restart_fail",
              index < POC_REQUIRED_RESTARTS ? &guard.receipts[index] : nullptr, valid_guard());
        if (guard.phase == Running) next_restart();
    }
    if (valid_guard() && guard.scratch.state == 2) {
        guard.scratch.state = 4;
        retain();
        print("scratch_interrupted");
    }
    print(guard.phase == Passed ? "survival_pass" : "boot");
    char     line[128]{};
    unsigned used = 0;
    uint64_t next = 0;
    for (;;) {
        const int c = std::getchar();
        if (c == EOF) {
            std::clearerr(stdin);
            vTaskDelay(pdMS_TO_TICKS(10));
        } else if (c == '\n' || c == '\r') {
            line[used] = 0;
            if (used) command(line);
            used = 0;
        } else if (used + 1 < sizeof(line))
            line[used++] = static_cast<char>(c);
        else
            used = 0;
        const auto now = static_cast<uint64_t>(esp_timer_get_time());
        if (now >= next) {
            print("sample");
            next = now + 1000000;
        }
    }
}
