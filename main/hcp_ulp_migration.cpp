// SPDX-License-Identifier: MIT
#include "hcp_ulp_migration.hpp"
#include "hcp_ulp.hpp"
#include "hcp_bus_esp32.hpp"
#include "ota.hpp"
#include "ulp_update_guard.hpp"
#include "ulp/resident_image.hpp"
#include "ulp/verification.hpp"
#include "diagnostics.hpp"
#include "syslog.hpp"
#include "board_profile.hpp"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "driver/uart.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_private/cache_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "hal/uart_ll.h"
#include "mbedtls/sha256.h"
#include "sodium/crypto_hash_sha256.h"
#include "soc/rtc.h"
#include "ulp_riscv.h"
#include <atomic>
#include <cstdio>
#include <cstring>

// The temporary HP owner depends on the pinned SDK's cache-disable mutex.
// It is not usable with an unreviewed flash arbitration model.
#if defined(CONFIG_SPI_FLASH_SHARE_SPI1_BUS) || defined(CONFIG_SPI_FLASH_AUTO_SUSPEND) ||          \
    defined(CONFIG_SPIRAM)
#error "ULP migration keeper requires the checked cache-disable flash lock"
#endif
#ifdef CONFIG_LIBSODIUM_USE_MBEDTLS_SHA
#error "ULP loaded-image verification requires the pinned software SHA implementation"
#endif
extern "C" {
extern supramatic::ulp::migration::Receipt hcp_ulp_migration_receipt;
}
namespace supramatic::ulp_migration {
namespace {
namespace m                       = ulp::migration;
constexpr auto        port        = static_cast<uart_port_t>(board::uart_number);
portMUX_TYPE          journal_mux = portMUX_INITIALIZER_UNLOCKED;
portMUX_TYPE          wire_mux    = portMUX_INITIALIZER_UNLOCKED;
m::Receipt            work{};
std::atomic<bool>     initialized{}, completed{}, management{};
std::atomic<uint32_t> requested{}, requested_target{}, requested_crc{}, requested_cookie{},
    loader_state{}, grant{}, grant_us{};
// loader_state: 0 idle, 1 UART owns pins, 2 staged, 3 LP owns pins, 4 stopped,
// 5 LP is acquiring pins, 6 neutral UART recovery hold.
StaticTask_t  loader_storage;
StackType_t   loader_stack[3072 / sizeof(StackType_t)];
TaskHandle_t  loader_task{};
QueueHandle_t events{};
uint32_t      prepared_cookie{}, prepared_bits{}, prepared_gap{}, prepared_hz{}, prepared_index{};
std::atomic<uint32_t> measured_release{}, load_error{};
std::atomic<uint32_t> first_target_ticks{};
std::atomic<bool>     loader_idle{true}, abort_candidate{};
bool                  used{};
m::Receipt            snapshot() {
    portENTER_CRITICAL(&journal_mux);
    const auto r = work;
    portEXIT_CRITICAL(&journal_mux);
    return r;
}
void hex(const uint8_t* source, char* output) {
    static constexpr char digit[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32; ++i) {
        output[i * 2]     = digit[source[i] >> 4U];
        output[i * 2 + 1] = digit[source[i] & 15U];
    }
    output[64] = 0;
}
void publish(m::Receipt r) {
    r.check = m::checksum(r);
    portENTER_CRITICAL(&journal_mux);
    work                      = r;
    hcp_ulp_migration_receipt = r;
    portEXIT_CRITICAL(&journal_mux);
    if (r.magic && syslog::configured()) {
        char source[65], target[65];
        hex(r.source_sha, source);
        hex(r.target_sha, target);
        char line[256];
        std::snprintf(line, sizeof(line),
                      "ULP_KERNEL nonce=%08x phase=%u error=%u from_cookie=%u to_cookie=%u\n",
                      static_cast<unsigned>(r.nonce), static_cast<unsigned>(r.phase),
                      static_cast<unsigned>(r.error), static_cast<unsigned>(r.source_cookie),
                      static_cast<unsigned>(r.target_cookie));
        diagnostics::ram_log.append(line,
                                    diagnostics::log_clock_ms ? diagnostics::log_clock_ms() : 0);
        std::snprintf(line, sizeof(line), "ULP_KERNEL nonce=%08x source=%s target=%s\n",
                      static_cast<unsigned>(r.nonce), source, target);
        diagnostics::ram_log.append(line,
                                    diagnostics::log_clock_ms ? diagnostics::log_clock_ms() : 0);
    }
}
uint64_t              now() { return static_cast<uint64_t>(esp_timer_get_time()); }
volatile ulp::Shared& target_channel() {
    return *reinterpret_cast<volatile ulp::Shared*>(
        0x50000000U + ulp::resident_image(prepared_index).contract.shared_offset);
}
bool digest_valid(const ulp::ResidentImage& image) {
    uint8_t digest[32]{};
    return ulp::resident_layout_valid(image.contract, image.layout) && image.bytes &&
           image.bytes % 4 == 0 && image.bytes <= ulp::reserve_bytes &&
           image.bytes >= image.contract.immutable_bytes &&
           mbedtls_sha256(image.binary, image.bytes, digest, 0) == 0 &&
           !std::memcmp(digest, image.contract.binary_sha, 32) &&
           mbedtls_sha256(image.binary, image.contract.immutable_bytes, digest, 0) == 0 &&
           !std::memcmp(digest, image.contract.immutable_sha, 32);
}
bool loaded_valid(const ulp::ResidentImage& image) {
    if (image.bytes % 4) return false;
    // Software SHA avoids a crypto-engine/NVS lock cycle while the other core
    // holds the flash-op mutex. The vendor implementation remains unmodified.
    crypto_hash_sha256_state hash;
    int                      error     = crypto_hash_sha256_init(&hash);
    uint32_t                 completed = 0;
    if (!error)
        error = ulp::hash_code_words(
            image.bytes / 4, true,
            [](uint32_t word) {
                return *reinterpret_cast<volatile const uint32_t*>(0x50000000U + word * 4);
            },
            [&](const uint32_t* words, size_t bytes) {
                return crypto_hash_sha256_update(&hash, reinterpret_cast<const uint8_t*>(words),
                                                 bytes);
            },
            [] { vTaskDelay(pdMS_TO_TICKS(1)); }, completed);
    uint8_t digest[32]{};
    if (!error) error = crypto_hash_sha256_final(&hash, digest);
    return !error && completed == image.bytes / 4 &&
           !std::memcmp(digest, image.contract.binary_sha, 32);
}
bool lp_started() {
    const auto& shared = target_channel();
    const auto  seq    = shared.report.sequence;
    if (seq & 1U) return false;
    __sync_synchronize();
    const bool good =
        shared.report.state.magic == ulp::magic && shared.report.state.schema == ulp::schema &&
        shared.report.state.cookie == prepared_cookie && shared.report.state.entries == 1 &&
        shared.report.state.bit_cycles == prepared_bits && !shared.report.state.pin_faults &&
        !shared.report.state.stack_faults;
    __sync_synchronize();
    return good && seq == shared.report.sequence;
}
void loader(void*) {
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        loader_idle.store(false);
        const auto& image = ulp::resident_image(prepared_index);
        // The other core holds the SDK flash-op mutex while UART owns HCP.
        auto error = ulp_riscv_load_binary(image.binary, image.bytes);
        if (error != ESP_OK || !loaded_valid(image)) {
            load_error.store(1);
            loader_idle.store(true);
            loader_state.store(4);
            continue;
        }
        auto& shared           = target_channel();
        shared.cookie          = prepared_cookie;
        shared.bit_cycles      = prepared_bits;
        shared.gap_cycles      = prepared_gap;
        shared.tick_hz         = prepared_hz;
        shared.tick_ratio      = ulp::tick_ratio(prepared_hz);
        shared.control.inhibit = 1;
        __sync_synchronize();
        shared.arm = prepared_cookie ^ ulp::magic;
        loader_state.store(2);
        bool       attempted = false;
        const auto until     = now() + 5000000;
        while (now() < until) {
            if (abort_candidate.load()) {
                load_error.store(4);
                attempted = true;
                break;
            }
            if (!grant.load()) {
                vTaskDelay(pdMS_TO_TICKS(1));
                continue;
            }
            const auto stamp = grant_us.load();
            if (static_cast<uint32_t>(now()) - stamp > 300) {
                grant.store(0);
                continue;
            }
            attempted = true;
            loader_state.store(5); // the keeper must remain silent through pin acquisition
            error = ulp_riscv_run();
            while (error == ESP_OK && static_cast<uint32_t>(now()) - stamp < 900 && !lp_started()) {
            }
            if (error == ESP_OK && lp_started()) {
                measured_release.store(static_cast<uint32_t>(now()) - stamp);
                loader_state.store(3);
                const auto observe_until = now() + 2000000;
                while (now() < observe_until) {
                    const auto& report = target_channel().report;
                    const auto  seq    = report.sequence;
                    if (!(seq & 1U)) {
                        __sync_synchronize();
                        const auto flags  = report.state.runtime_flags;
                        const auto status = report.state.last_status_ticks;
                        __sync_synchronize();
                        if (seq == report.sequence && (flags & 2U)) {
                            first_target_ticks.store(status);
                            break;
                        }
                    }
                    vTaskDelay(pdMS_TO_TICKS(1));
                }
            } else {
                ulp_riscv_timer_stop();
                ulp_riscv_reset();
                load_error.store(2);
            }
            break;
        }
        if (!attempted) {
            load_error.store(3);
        }
        loader_idle.store(true);
        if (load_error.load()) loader_state.store(4);
    }
}

bool prepare_uart() {
    uart_config_t config{};
    config.baud_rate  = board::baud_rate;
    config.data_bits  = UART_DATA_8_BITS;
    config.parity     = UART_PARITY_EVEN;
    config.stop_bits  = UART_STOP_BITS_1;
    config.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
    config.source_clk = UART_SCLK_DEFAULT;
    if (uart_param_config(port, &config) != ESP_OK ||
        uart_driver_install(port, 1024, 0, 16, &events, 0) != ESP_OK)
        return false;
    // This preparation deliberately does not touch the RTC-owned pins.
    if (uart_set_rx_timeout(port, 10) != ESP_OK) return false;
    uart_set_always_rx_timeout(port, true);
    return true;
}
bool prepare_uart_pins() {
    // The pinned S3 GPIO/UART APIs set the digital routing while RTC IO
    // still owns the pads. Finish every fallible check before stopping the LP.
    return rtc_gpio_is_valid_gpio(static_cast<gpio_num_t>(board::rx_gpio)) &&
           rtc_gpio_is_valid_gpio(static_cast<gpio_num_t>(board::tx_gpio)) &&
           gpio_set_level(static_cast<gpio_num_t>(board::tx_gpio), 1) == ESP_OK &&
           gpio_set_direction(static_cast<gpio_num_t>(board::tx_gpio), GPIO_MODE_OUTPUT) ==
               ESP_OK &&
           uart_set_pin(port, board::tx_gpio, board::rx_gpio, UART_PIN_NO_CHANGE,
                        UART_PIN_NO_CHANGE) == ESP_OK;
}
void select_uart_pads() {
    // IDF 5.5.4 rtc_gpio_deinit only rejects invalid RTC GPIO numbers.
    // Both are validated before the LP is retired.
    (void)rtc_gpio_deinit(static_cast<gpio_num_t>(board::rx_gpio));
    (void)rtc_gpio_deinit(static_cast<gpio_num_t>(board::tx_gpio));
}
bool observe_source_gap(m::Receipt& r, uint32_t gap) {
    if (gap <= r.source_gap_ticks) return true;
    if (r.source_index != r.target_index) {
        r.error = 15;
        return false;
    }
    r.source_gap_ticks = gap;
    return true;
}
bool take_over(m::Receipt& r, uint32_t expected_crc) {
    if (!prepare_uart_pins()) return false;
    const auto&         image   = ulp::resident_image(r.source_index);
    const auto          started = now();
    ulp::ResidentReport report{};
    uint32_t            previous = ~0U;
    const auto          base     = image.contract.shared_offset + image.contract.report_offset;
    auto                word     = [](uint32_t offset) {
        return *reinterpret_cast<volatile const uint32_t*>(0x50000000U + offset);
    };
    while (now() - started < 3000000) {
        // During wire traffic inspect only three words. Copy the public report
        // only after observing a completed reply in its RTU idle interval.
        const auto sequence = word(base);
        __sync_synchronize();
        const auto stamp = word(base + 8 + offsetof(ulp::State, last_status_ticks));
        __sync_synchronize();
        const bool fresh =
            !(sequence & 1U) && sequence == word(base) && stamp != previous &&
            static_cast<uint32_t>(rtc_time_get()) - stamp <= ulp::us_to_ticks(300, r.tick_hz);
        const bool read =
            fresh && ulp::read_resident_report(image.contract, image.layout, word, report);
        if (read &&
            (report.state.pin_faults || report.state.stack_faults ||
             report.state.rx_timing_errors || report.state.tx_timing_errors ||
             report.state.overflows || report.state.parity_errors || report.state.framing_errors ||
             report.counters.crc_errors != expected_crc || report.counters.malformed_frames ||
             report.counters.exceptions || report.counters.output_too_small))
            return false;
        if (read && report.state.inhibited && report.state.control_epoch &&
            report.state.cookie == r.source_cookie && report.state.entries == 1 &&
            motion_feedback_valid(report.garage, report.state.now_us) &&
            !door_moving(report.garage.state) && (report.state.runtime_flags & 2U)) {
            previous = report.state.last_status_ticks;
            const uint32_t age =
                static_cast<uint32_t>(rtc_time_get()) - report.state.last_status_ticks;
            if (age <= ulp::us_to_ticks(300, r.tick_hz)) {
                if (!observe_source_gap(r, report.state.max_status_gap_ticks)) return false;
                portENTER_CRITICAL(&wire_mux);
                // Recheck immediately before retiring the source. No takeover
                // is attempted at an arbitrary gap or during an LP response.
                const uint32_t fresh =
                    static_cast<uint32_t>(rtc_time_get()) - report.state.last_status_ticks;
                bool ok = fresh <= ulp::us_to_ticks(350, r.tick_hz);
                if (ok) {
                    ulp_riscv_timer_stop();
                    ulp_riscv_reset();
                    select_uart_pads();
                    r.takeover_us = static_cast<uint32_t>(ulp::ticks_to_us(
                        static_cast<uint32_t>(rtc_time_get()) - report.state.last_status_ticks,
                        r.tick_hz));
                }
                portEXIT_CRITICAL(&wire_mux);
                if (ok) {
                    r.source_last_status_ticks = report.state.last_status_ticks;
                    return true;
                }
                if (r.takeover_us) return false;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return false;
}
void trace_keeper(const m::Receipt& r, const char* kind, const uint8_t* data, size_t bytes) {
    if (!syslog::configured()) return;
    char                  prefix[129]{}, line[256];
    static constexpr char digit[] = "0123456789abcdef";
    if (bytes > 64) bytes = 64;
    for (size_t i = 0; i < bytes; ++i) {
        prefix[i * 2]     = digit[data[i] >> 4U];
        prefix[i * 2 + 1] = digit[data[i] & 15U];
    }
    std::snprintf(line, sizeof(line), "ULP_KEEPER nonce=%08x kind=%s prefix_bytes=%u prefix=%s",
                  static_cast<unsigned>(r.nonce), kind, static_cast<unsigned>(bytes), prefix);
    diagnostics::ram_log.append(line, diagnostics::log_clock_ms ? diagnostics::log_clock_ms() : 0);
}
bool neutral_keeper(m::Receipt& r, bool restoring = false) {
    if (restoring && (!r.restored || std::memcmp(r.source_sha, r.target_sha, 32) ||
                      prepared_index != r.source_index))
        return false;
    hcp::ContinuousResponder responder;
    uint8_t                  rx[64]{}, tx[21]{}, last_tx[sizeof(tx)]{};
    size_t                   used_bytes     = 0;
    size_t                   last_tx_len    = 0;
    bool                     discard        = false;
    bool                     reported       = false;
    auto                     abort_transfer = [&] {
        if (!restoring) abort_candidate.store(true);
    };
    const uint32_t errors_before = r.keeper_errors, status_before = r.keeper_status;
    uint32_t       last_status_ticks =
        r.keeper_last_status_ticks ? r.keeper_last_status_ticks : r.source_last_status_ticks;
    const auto until = now() + 6000000;
    while (loader_state.load() != 3 && loader_state.load() != 4) {
        if (now() >= until) {
            abort_candidate.store(true);
            grant.store(0);
        }
        if (grant.load() || loader_state.load() == 5) {
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        uart_event_t event{};
        if (xQueueReceive(events, &event, pdMS_TO_TICKS(1)) != pdTRUE) continue;
        if (event.type != UART_DATA || event.size > 1024 || uxQueueMessagesWaiting(events) >= 16) {
            ++r.keeper_errors;
            abort_transfer();
            if (!reported) {
                trace_keeper(r, "driver", rx, 0);
                reported = true;
            }
            discard = true;
            (void)uart_flush_input(port);
            (void)xQueueReset(events);
            continue;
        }
        size_t  left = event.size;
        uint8_t chunk[64];
        while (left) {
            const auto wanted = left < sizeof(chunk) ? left : sizeof(chunk);
            const int  n      = uart_read_bytes(port, chunk, wanted, 0);
            if (n <= 0 || static_cast<size_t>(n) > wanted) {
                ++r.keeper_errors;
                abort_transfer();
                discard = true;
                break;
            }
            left -= static_cast<size_t>(n);
            if (static_cast<size_t>(n) > sizeof(rx) - used_bytes) {
                discard = true;
                abort_transfer();
            }
            if (!discard) {
                std::memcpy(rx + used_bytes, chunk, n);
                used_bytes += n;
            }
        }
        if (!event.timeout_flag) continue;
        if (!used_bytes && !discard) continue;
        if (discard) {
            ++r.keeper_errors;
            abort_transfer();
            if (!reported) {
                trace_keeper(r, "discard", rx, used_bytes);
                reported = true;
            }
            used_bytes = 0;
            discard    = false;
            continue;
        }
        // Half-duplex RS-485 (A131) echoes our own reply onto UART RX. Discard only an
        // exact byte-for-byte match of the reply just transmitted; any altered echo
        // falls through to responder.process() and aborts the handoff.
        if (last_tx_len && used_bytes == last_tx_len &&
            std::memcmp(rx, last_tx, last_tx_len) == 0) {
            last_tx_len = 0;
            used_bytes  = 0;
            continue;
        }
        last_tx_len                 = 0;
        const bool  matching_status = used_bytes >= 15 && rx[12] == 3 && hcp::get_u16(rx + 8) <= 2;
        const auto  count           = responder.process(rx, used_bytes, tx, sizeof(tx), now());
        const auto& health          = responder.counters();
        if (health.crc_errors || health.malformed_frames || health.exceptions ||
            health.output_too_small) {
            abort_transfer();
            if (!reported) {
                trace_keeper(r, "protocol", rx, used_bytes);
                reported = true;
            }
        }
        const auto& garage = responder.snapshot();
        if (door_moving(garage.state) || (garage.actuator_error_valid && garage.actuator_error))
            abort_transfer();
        used_bytes = 0;
        if (!count) continue;
        bool     sent    = false;
        uint32_t done_us = 0, done_ticks = 0;
        portENTER_CRITICAL(&wire_mux);
        auto* hw = UART_LL_GET_HW(board::uart_number);
        if (uart_ll_is_tx_idle(hw)) {
            // One bounded reply fits the hardware FIFO. No SDK TX queue, wait
            // semaphore or task wakeup is used to establish the wire boundary.
            uart_ll_write_txfifo(hw, tx, count);
            const auto deadline = now() + 6000;
            while (!uart_ll_is_tx_idle(hw) && now() < deadline) {}
            sent       = uart_ll_is_tx_idle(hw);
            done_us    = static_cast<uint32_t>(now());
            done_ticks = static_cast<uint32_t>(rtc_time_get());
        }
        portEXIT_CRITICAL(&wire_mux);
        if (!sent) {
            ++r.keeper_errors;
            abort_transfer();
            continue;
        }
        std::memcpy(last_tx, tx, count);
        last_tx_len = count;
        ++r.keeper_replies;
        if (count == 21 && matching_status) {
            ++r.keeper_status;
            const uint32_t gap = done_ticks - last_status_ticks;
            if (gap > r.maximum_gap_ticks) r.maximum_gap_ticks = gap;
            last_status_ticks          = done_ticks;
            r.keeper_last_status_ticks = done_ticks;
        }
        if (r.keeper_status - status_before >= 3 && !abort_candidate.load() &&
            (restoring || r.keeper_errors == errors_before) &&
            motion_feedback_valid(garage, now()) && !door_moving(garage.state) &&
            loader_state.load() == 2) {
            grant_us.store(done_us);
            grant.store(1);
        }
    }
    const auto& c = responder.counters();
    r.keeper_errors += c.crc_errors + c.malformed_frames + c.exceptions + c.output_too_small;
    r.release_us = measured_release.load();
    return loader_state.load() == 3 && (restoring || r.keeper_errors == errors_before) &&
           r.keeper_status - status_before >= 3;
}
unsigned display(uint32_t value) { return static_cast<unsigned>(value); }
int      response(httpd_req_t* req, int status, const char* message) {
    httpd_resp_set_status(req, status == 202   ? "202 Accepted"
                                    : status == 200 ? "200 OK"
                                    : status == 403 ? "403 Forbidden"
                                    : status == 400 ? "400 Bad Request"
                                                    : "409 Conflict");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const auto sent = httpd_resp_send(req, message, HTTPD_RESP_USE_STRLEN);
    return status >= 400 ? ESP_FAIL : sent;
}
bool current_same_proof(const m::Receipt& prior, uint32_t cookie, const uint8_t active_sha[32]) {
    return m::passed(prior) && prior.owner_confirmed && prior.target_cookie == cookie &&
           !std::memcmp(prior.source_sha, prior.target_sha, 32) &&
           !std::memcmp(prior.target_sha, active_sha, 32) &&
           !std::memcmp(prior.authorizing_elf, esp_app_get_description()->app_elf_sha256, 32);
}
bool apply_same_baseline(m::Receipt& r, const m::Receipt& prior,
                         const uint8_t active_sha[32]) noexcept {
    if (r.target_index == r.source_index) return true;
    if (!current_same_proof(prior, r.source_cookie, active_sha)) {
        r.error = 16;
        return false;
    }
    const auto observed = r.source_gap_ticks;
    r.source_gap_ticks  = prior.source_gap_ticks;
    return observe_source_gap(r, observed);
}
bool pending_ota_boot() {
    const auto*          running = esp_ota_get_running_partition();
    esp_ota_img_states_t boot{};
    return esp_reset_reason() == ESP_RST_SW && running &&
           esp_ota_get_state_partition(running, &boot) == ESP_OK &&
           boot == ESP_OTA_IMG_PENDING_VERIFY;
}
} // namespace
void initialize() {
    if (initialized.exchange(true)) return;
    auto             r = hcp_ulp_migration_receipt;
    const m::Receipt empty{};
    if (esp_reset_reason() == ESP_RST_POWERON ||
        std::memcmp(&r, &empty, offsetof(m::Receipt, check)) == 0) {
        r = {};
    } else if (!m::valid(r)) {
        if (pending_ota_boot() && r.magic != m::journal_magic && !m::has_trial_fields(r)) {
            // Legacy firmware left these bytes uninitialized. A recognizable trial stays inhibited.
            r = {};
        } else {
            r.magic           = m::journal_magic;
            r.phase           = m::Failed;
            r.error           = 20;
            r.owner_confirmed = 0;
        }
    }
    publish(r);
}
bool allows(const ulp::Contract& c, uint32_t cookie) { return m::installed(snapshot(), c, cookie); }
bool motion_allowed() {
    const auto r = snapshot();
    return r.magic == 0 || ((m::passed(r) || m::recovered(r)) && r.owner_confirmed == 1 &&
                            r.target_cookie == hcp_ulp_retained.owner.cookie);
}
bool busy() { return management.load() || loader_state.load() == 6; }
void run_pending(UlpHcpBus& bus) {
    const auto nonce = requested.exchange(0);
    if (!nonce) return;
    const auto expected_crc    = requested_crc.load();
    const auto expected_cookie = requested_cookie.load();
    const auto old             = read_hcp_observation();
    const auto prior           = snapshot();
    loader_state.store(0);
    grant.store(0);
    first_target_ticks.store(0);
    abort_candidate.store(false);
    m::Receipt r{};
    r.magic         = m::journal_magic;
    r.nonce         = nonce;
    r.phase         = m::Preparing;
    r.source_index  = ulp::active_resident();
    r.target_index  = requested_target.load();
    r.source_cookie = old.transport.ulp.cookie;
    r.target_cookie = esp_random() | 1U;
    if (r.target_cookie == r.source_cookie) r.target_cookie ^= 0x80000000U;
    r.bit_cycles       = old.transport.ulp.bit_cycles;
    r.tick_hz          = *reinterpret_cast<volatile uint32_t*>(0x50000000U +
                                                               ulp::active_contract().shared_offset + 12);
    r.source_gap_ticks = old.transport.ulp.max_status_gap_ticks;
    (void)apply_same_baseline(r, prior, ulp::active_contract().binary_sha);
    std::memcpy(r.source_sha, ulp::active_contract().binary_sha, 32);
    const auto& target = ulp::resident_image(r.target_index);
    std::memcpy(r.target_sha, target.contract.binary_sha, 32);
    std::memcpy(r.requested_sha, r.target_sha, 32);
    std::memcpy(r.authorizing_elf, esp_app_get_description()->app_elf_sha256, 32);
    publish(r);
    bool keeper_active = false, locked = false;
    if (!r.error && (!bus.drained() || old.transport.ulp.cookie != expected_cookie ||
                     !ulp::restart_ready(old, now(), expected_crc) || !digest_valid(target) ||
                     !digest_valid(ulp::resident_image(r.source_index)) || !prepare_uart()))
        r.error = 1;
    if (!r.error) {
        if (!loader_idle.load()) r.error = 14;
    }
    if (!r.error) {
        prepared_cookie = r.target_cookie;
        prepared_bits   = r.bit_cycles;
        prepared_gap    = *reinterpret_cast<volatile uint32_t*>(
            0x50000000U + ulp::active_contract().shared_offset + 8);
        prepared_hz    = r.tick_hz;
        prepared_index = r.target_index;
        load_error.store(0);
        measured_release.store(0);
        if (!loader_task)
            loader_task = xTaskCreateStaticPinnedToCore(loader, "hcp_kernel", 3072, nullptr, 5,
                                                        loader_stack, &loader_storage, 0);
        if (!loader_task) r.error = 2;
    }
    if (!r.error) {
        spi_flash_op_lock();
        locked = true;
        if (!take_over(r, expected_crc))
            r.error = r.error ? r.error : 3;
        else {
            (void)uart_flush_input(port);
            (void)xQueueReset(events);
            keeper_active = true;
            r.phase       = m::Keeper;
            publish(r);
            loader_state.store(1);
            xTaskNotifyGive(loader_task);
            if (!neutral_keeper(r)) r.error = 32 + load_error.load();
        }
    }
    if (keeper_active && loader_state.load() == 4) {
        // One compensating restoration, never a second candidate attempt.
        // Keep the UART owner alive while restoring the already verified source.
        const auto until = now() + 10000;
        while (!loader_idle.load() && now() < until) vTaskDelay(pdMS_TO_TICKS(1));
        if (loader_idle.load() && prepare_uart_pins()) {
            select_uart_pads();
            (void)uart_flush_input(port);
            (void)xQueueReset(events);
            r.restored     = 1;
            r.target_index = r.source_index;
            std::memcpy(r.target_sha, r.source_sha, 32);
            prepared_index  = r.source_index;
            prepared_cookie = esp_random() | 1U;
            if (prepared_cookie == r.source_cookie) prepared_cookie ^= 0x80000000U;
            r.target_cookie = prepared_cookie;
            grant.store(0);
            first_target_ticks.store(0);
            load_error.store(0);
            abort_candidate.store(false);
            loader_state.store(1);
            xTaskNotifyGive(loader_task);
            (void)neutral_keeper(r, true);
        }
    }
    if (loader_state.load() == 3) {
        if (locked) {
            spi_flash_op_unlock();
            locked = false;
        }
        // Publish the exact new lifetime before attaching. A rollback app may
        // read this known signed kernel; it cannot assume its own C++ layout.
        r.phase = m::Installed;
        publish(r);
        ulp::bind_resident(r.target_index, r.target_cookie);
        if (!bus.reattach())
            r.error = r.error ? r.error : 8;
        else {
            r.phase = m::Observing;
            publish(r);
            bus.poll(now());
            auto       last_status = bus.diagnostics().ulp.last_status_us;
            const auto until       = now() + 5000000;
            while (now() < until && !r.error && (r.target_status < 3 || !bus.healthy())) {
                bus.poll(now());
                const auto& d = bus.diagnostics();
                if (d.ulp.last_status_us > last_status) {
                    ++r.target_status;
                    last_status = d.ulp.last_status_us;
                }
                if (d.ulp.max_status_gap_ticks > r.maximum_gap_ticks)
                    r.maximum_gap_ticks = d.ulp.max_status_gap_ticks;
                if (d.rx_driver_errors || d.rx_overflows || d.parity_errors || d.frame_errors ||
                    d.tx_errors || bus.counters().crc_errors || bus.counters().malformed_frames ||
                    bus.counters().exceptions || bus.counters().output_too_small)
                    r.error = r.error ? r.error : 9;
                vTaskDelay(pdMS_TO_TICKS(1));
            }
            if (!bus.healthy() || r.target_status < 3 ||
                !motion_feedback_valid(bus.snapshot(), now()) || door_moving(bus.snapshot().state))
                r.error = r.error ? r.error : 10;
            const auto first = first_target_ticks.load();
            if (!first)
                r.error = r.error ? r.error : 13;
            else {
                const uint32_t gap = first - r.keeper_last_status_ticks;
                if (gap > r.maximum_gap_ticks) r.maximum_gap_ticks = gap;
            }
        }
    } else if (keeper_active) {
        // Do not restore an uncertain UART/LP ownership state automatically.
        // Keep motion inhibited and report the failed transaction for recovery.
        r.error = r.error ? r.error : 11;
        r.phase = m::Failed;
        publish(r);
        // If source restoration failed, retain the known UART owner instead of
        // deleting the only responder. No further candidate attempt is made.
        if (loader_state.load() == 4 && prepare_uart_pins()) {
            select_uart_pads();
            (void)uart_flush_input(port);
            (void)xQueueReset(events);
            loader_state.store(6);
            grant.store(0);
            abort_candidate.store(true);
            (void)neutral_keeper(r);
        }
    }
    if (events) {
        (void)uart_driver_delete(port);
        events = nullptr;
    }
    if (locked) spi_flash_op_unlock();
    r.phase = r.error ? m::Failed : m::Passed;
    r.check = m::checksum(r);
    if (!r.error && !m::passed(r)) {
        r.phase = m::Failed;
        r.error = 12;
    }
    publish(r);
    diagnostics::print("ULP_MIGRATION nonce=%u phase=%u error=%u keeper_status=%u target_status=%u "
                       "gap=%u limit=%u\n",
                       display(r.nonce), display(r.phase), display(r.error),
                       display(r.keeper_status), display(r.target_status),
                       display(r.maximum_gap_ticks), display(r.source_gap_ticks));
    completed.store(true);
}
void poll_management() {
    if (!completed.exchange(false)) return;
    // Even a passing software receipt needs the owner's E4 observation before
    // the trial can release motion or become evidence for a changed kernel.
    if (management.exchange(false)) ota::end_management();
}
int status_json(char* out, size_t cap) {
    const auto r = snapshot();
    char       source[65], target[65], requested_hash[65];
    hex(r.source_sha, source);
    hex(r.target_sha, target);
    hex(r.requested_sha, requested_hash);
    return std::snprintf(
        out, cap,
        "{\"nonce\":%u,\"phase\":%u,\"error\":%u,\"source_cookie\":%u,\"target_cookie\":%u,"
        "\"source_index\":%u,\"target_index\":%u,\"keeper_status\":%u,\"target_status\":%u,"
        "\"keeper_errors\":%u,\"maximum_gap_ticks\":%u,\"source_gap_ticks\":%u,"
        "\"takeover_us\":%u,\"release_us\":%u,\"owner_confirmed\":%s,\"ota_granted\":false,"
        "\"source_sha256\":\"%s\",\"target_sha256\":\"%s\",\"requested_sha256\":\"%s\","
        "\"restored\":%s,\"keeper_hold\":%s}",
        display(r.nonce), display(r.phase), display(r.error), display(r.source_cookie),
        display(r.target_cookie), display(r.source_index), display(r.target_index),
        display(r.keeper_status), display(r.target_status), display(r.keeper_errors),
        display(r.maximum_gap_ticks), display(r.source_gap_ticks), display(r.takeover_us),
        display(r.release_us), display(r.owner_confirmed) ? "true" : "false", source, target,
        requested_hash, r.restored ? "true" : "false", loader_state.load() == 6 ? "true" : "false");
}
int probe(httpd_req_t* req, const char* session, bool (*authorized)(const char*)) {
    if (!authorized(session)) return response(req, 403, "Invalid update session");
    const auto*          running = esp_ota_get_running_partition();
    esp_ota_img_states_t boot{};
    if (!running || esp_ota_get_state_partition(running, &boot) != ESP_OK ||
        (boot != ESP_OTA_IMG_VALID && boot != ESP_OTA_IMG_UNDEFINED) ||
        !ota::version(esp_app_get_description()->version).valid)
        return response(req, 409, "Confirmed development image required");
    char action[16]{}, mode[24]{}, nonce_text[9]{}, confirmation[32]{};
    if (req->content_len ||
        httpd_req_get_hdr_value_str(req, "X-ULP-Mode", mode, sizeof(mode)) != ESP_OK ||
        std::strcmp(mode, "development") ||
        httpd_req_get_hdr_value_str(req, "X-ULP-Action", action, sizeof(action)) != ESP_OK ||
        httpd_req_get_hdr_value_len(req, "X-ULP-Nonce") != 8 ||
        httpd_req_get_hdr_value_str(req, "X-ULP-Nonce", nonce_text, sizeof(nonce_text)) != ESP_OK)
        return response(req, 400, "Explicit development action and nonce required");
    uint32_t nonce = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const auto c = nonce_text[i];
        const int  v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return response(req, 400, "Invalid nonce");
        nonce = (nonce << 4U) | static_cast<uint32_t>(v);
    }
    if (!nonce) return response(req, 400, "Nonzero nonce required");
    if (!std::strcmp(action, "recover")) {
        const auto prior   = snapshot();
        const auto current = read_hcp_observation();
        const auto ts      = now();
        const auto count   = current.counters.crc_errors;
        if (!m::valid(prior) || prior.phase != m::Failed || prior.nonce != nonce ||
            !ulp_update::crc_ready(current, ts) || !ulp::restart_ready(current, ts, count) ||
            current.transport.ulp.cookie != hcp_ulp_retained.owner.cookie ||
            std::memcmp(ulp::active_contract().binary_sha, prior.source_sha, 32) ||
            httpd_req_get_hdr_value_str(req, "X-Confirm-Drive", confirmation,
                                        sizeof(confirmation)) != ESP_OK ||
            std::strcmp(confirmation, "NORMAL_NO_07"))
            return response(
                req, 409,
                "Verified original kernel and explicit E4 normal-operation observation required");
        if (m::recovered(prior)) return response(req, 200, "Source recovery already accepted");
        ota::ManagementGuard lock(true);
        if (!lock) return response(req, 409, "Management busy");
        auto r            = prior;
        r.restored        = 1;
        r.owner_confirmed = 1;
        r.target_index    = ulp::active_resident();
        r.target_cookie   = current.transport.ulp.cookie;
        std::memcpy(r.target_sha, r.source_sha, 32);
        publish(r);
        ulp_update::reset_after_migration();
        ota::retire_kernel_restart_proof();
        release_update_inhibit();
        used = false;
        return response(
            req, 200,
            "Original kernel recovered; failed trial retained and fresh OTA proofs required");
    }
    if (!std::strcmp(action, "confirm")) {
        const auto prior = snapshot();
        if (!m::passed(prior) || prior.nonce != nonce ||
            prior.target_cookie != hcp_ulp_retained.owner.cookie ||
            httpd_req_get_hdr_value_str(req, "X-Confirm-Drive", confirmation,
                                        sizeof(confirmation)) != ESP_OK ||
            std::strcmp(confirmation, "NORMAL_NO_07"))
            return response(
                req, 409, "Passing receipt and explicit E4 normal-operation observation required");
        if (prior.owner_confirmed) return response(req, 200, "Kernel trial already accepted");
        ota::ManagementGuard lock(true);
        const auto           current = read_hcp_observation();
        const auto           ts      = now();
        const auto           count   = current.counters.crc_errors;
        if (!lock || !ulp_update::crc_ready(current, ts) ||
            !ulp::restart_ready(current, ts, count) ||
            current.transport.ulp.cookie != prior.target_cookie)
            return response(req, 409, "Fresh stationary drive and idle management required");
        auto r            = prior;
        r.owner_confirmed = 1;
        publish(r);
        ulp_update::reset_after_migration();
        ota::retire_kernel_restart_proof();
        release_update_inhibit();
        used = false;
        return response(req, 200,
                        "Kernel trial accepted; fresh restart/flash proofs required before OTA");
    }
    const bool same = !std::strcmp(action, "same");
    if (!same && std::strcmp(action, "candidate"))
        return response(req, 400, "Unknown kernel action");
    if (ota::busy() || !ota::try_management())
        return response(req, 409, "Update or management busy");
    const auto prior = snapshot();
    if (used || prior.nonce == nonce) {
        ota::end_management();
        return response(req, 409, "Single trial with a new nonce required");
    }
    const auto before = read_hcp_observation();
    if (!same && !current_same_proof(prior, before.transport.ulp.cookie,
                                     ulp::active_contract().binary_sha)) {
        ota::end_management();
        return response(req, 409,
                        "Confirmed same-kernel trial required for this bridge and resident");
    }
    const auto count    = before.counters.crc_errors;
    const auto started  = now();
    bool       admitted = authorized(session) && ulp_update::crc_ready(before, started) &&
                    ulp::restart_ready(before, started, count);
    if (admitted) admitted = acquire_update_inhibit();
    const auto after = read_hcp_observation();
    if (!admitted || !authorized(session) || !ulp::restart_ready(after, now(), count) ||
        after.transport.ulp.cookie != before.transport.ulp.cookie) {
        release_update_inhibit();
        ota::end_management();
        return response(req, 409, "Fresh stationary drive and neutral source owner required");
    }
    used = true;
    management.store(true);
    requested_target.store(same ? ulp::active_resident() : 1);
    requested_crc.store(count);
    requested_cookie.store(before.transport.ulp.cookie);
    requested.store(nonce);
    return response(req, 202, "Single neutral kernel handoff scheduled; no OTA or NVS write");
}
} // namespace supramatic::ulp_migration
