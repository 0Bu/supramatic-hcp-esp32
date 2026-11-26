// SPDX-License-Identifier: AGPL-3.0-only
#include "diagnostics.hpp"
#include "monitoring.hpp"
#include "syslog.hpp"
#include "logic/diagnostic_report.hpp"
#include "logic/mcp.hpp"
#include "hcp_bus_esp32.hpp"
#include "board_profile.hpp"
#include "esp_app_desc.h"
#include "esp_core_dump.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <algorithm>
#include <string_view>

namespace supramatic::diagnostics {
namespace {
std::atomic<vprintf_like_t> console_output{};
CrashInfo                   crash;
char                        elf_sha256[65]{};
std::atomic<uint32_t>       owner_stack{}, owner_heartbeat{};
std::atomic<bool>           owner_seen{};
uint64_t                    last_stack_sample{}; // main owner only

uint64_t clock_ms() { return static_cast<uint64_t>(esp_timer_get_time()) / 1000; }

int capture_sdk_log(const char* format, va_list args) {
    char    line[384]{};
    va_list copy;
    va_copy(copy, args);
    const int count = std::vsnprintf(line, sizeof(line), format, copy);
    va_end(copy);
    // Parse the SDK header, never search user-controlled message contents for a project tag.
    const char* tag = std::strstr(line, ") ");
    if (count >= 0 && tag &&
        (std::strncmp(tag + 2, "startup:", 8) == 0 || std::strncmp(tag + 2, "homekit:", 8) == 0 ||
         std::strncmp(tag + 2, "matter:", 7) == 0 || std::strncmp(tag + 2, "hcp:", 4) == 0 ||
         std::strncmp(tag + 2, "setup:", 6) == 0))
        ram_log.append(line, clock_ms());
    const auto output = console_output.load(std::memory_order_relaxed);
    return output ? output(format, args) : 0;
}

const char* reset_name(esp_reset_reason_t reason) {
    switch (reason) {
    case ESP_RST_POWERON:
        return "power_on";
    case ESP_RST_EXT:
        return "external";
    case ESP_RST_SW:
        return "software";
    case ESP_RST_PANIC:
        return "panic";
    case ESP_RST_INT_WDT:
        return "interrupt_watchdog";
    case ESP_RST_TASK_WDT:
        return "task_watchdog";
    case ESP_RST_WDT:
        return "watchdog";
    case ESP_RST_DEEPSLEEP:
        return "deep_sleep";
    case ESP_RST_BROWNOUT:
        return "brownout";
    case ESP_RST_SDIO:
        return "sdio";
    case ESP_RST_USB:
        return "usb";
    case ESP_RST_JTAG:
        return "jtag";
    case ESP_RST_EFUSE:
        return "efuse";
    case ESP_RST_PWR_GLITCH:
        return "power_glitch";
    case ESP_RST_CPU_LOCKUP:
        return "cpu_lockup";
    default:
        return "unknown";
    }
}

void read_crash() {
    const auto* partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                     ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
    if (!partition) {
        crash.status = "read_error";
        crash.error  = ESP_ERR_NOT_FOUND;
        return;
    }
    uint32_t stored_size{};
    crash.error = esp_partition_read(partition, 0, &stored_size, sizeof(stored_size));
    if (crash.error != ESP_OK) {
        crash.status = "read_error";
        return;
    }
    // IDF 5.5.4 reports an erased size word as INVALID_SIZE, also used for corrupt dumps.
    // Check the SDK's blank marker first; never erase evidence to silence that error.
    if (stored_size == UINT32_MAX) return;
    const auto checked = esp_core_dump_image_check();
    if (checked == ESP_ERR_NOT_FOUND) return;
    crash.error = checked;
    if (checked != ESP_OK) {
        crash.status = checked == ESP_ERR_INVALID_CRC || checked == ESP_ERR_INVALID_SIZE
                           ? "corrupt"
                           : "read_error";
        return;
    }
    size_t     address{}, bytes{};
    const auto image = esp_core_dump_image_get(&address, &bytes);
    if (image != ESP_OK || bytes > 0x20000) {
        crash.status = "read_error";
        crash.error  = image != ESP_OK ? image : ESP_ERR_INVALID_SIZE;
        return;
    }
    crash.bytes = static_cast<uint32_t>(bytes);
    esp_core_dump_summary_t summary{};
    crash.error = esp_core_dump_get_summary(&summary);
    if (crash.error != ESP_OK) {
        crash.status = "summary_unavailable";
        return;
    }
    crash.status = "valid";
    crash.pc     = summary.exc_pc;
    std::memcpy(crash.task, summary.exc_task, sizeof(summary.exc_task));
    // ESP-IDF 5.5.4 stores the configured lowercase app ELF SHA string in the dump note.
    // Older builds stored only a prefix. Preserve it for triage without attributing the crash.
    const auto*            sha = reinterpret_cast<const char*>(summary.app_elf_sha256);
    const std::string_view stored(sha, strnlen(sha, sizeof(summary.app_elf_sha256)));
    if (stored.size() >= 8 && stored.size() < sizeof(summary.app_elf_sha256) &&
        stored.size() < sizeof(crash.elf_sha256) &&
        stored.find_first_not_of("0123456789abcdef") == std::string_view::npos &&
        stored.find_first_not_of('0') != std::string_view::npos) {
        std::memcpy(crash.elf_sha256, stored.data(), stored.size());
        const std::string_view running(elf_sha256);
        if (stored.size() == running.size() &&
            running.find_first_not_of('0') != std::string_view::npos)
            crash.build_match = stored == running ? "matching" : "foreign";
    }
    crash.depth             = std::min(static_cast<size_t>(summary.exc_bt_info.depth), size_t{16});
    crash.backtrace_corrupt = summary.exc_bt_info.corrupted;
    for (size_t i = 0; i < crash.depth; ++i) crash.backtrace[i] = summary.exc_bt_info.bt[i];
}
} // namespace

void initialize() {
    // HCP has started. Only bounded RAM logging and read-only crash inspection happen here.
    // Boot-time SDK dump checking is disabled so it cannot delay initial bus startup.
    if (console_output.load(std::memory_order_relaxed)) return;
    log_clock_ms = clock_ms;
    console_output.store(esp_log_set_vprintf(capture_sdk_log), std::memory_order_relaxed);
    // Use the running descriptor as the full hash independently of the stored dump.
    constexpr char hex[]  = "0123456789abcdef";
    const auto*    digest = esp_app_get_description()->app_elf_sha256;
    for (size_t i = 0; i < 32; ++i) {
        elf_sha256[2 * i]     = hex[digest[i] >> 4];
        elf_sha256[2 * i + 1] = hex[digest[i] & 15];
    }
    read_crash();
    print("DIAGNOSTICS reset=%s crash=%s crash_build=%s version=%.31s elf=%s\n",
          reset_name(esp_reset_reason()), crash.status, crash.build_match,
          esp_app_get_description()->version, elf_sha256);
}

uint32_t owner_stack_free() { return owner_stack.load(std::memory_order_relaxed); }
void     trace_memory(const char* stage) {
    if (!syslog::configured()) return;
    constexpr auto caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const auto     now  = clock_ms();
    char           line[144]{};
    std::snprintf(line, sizeof(line),
                      "MEMORY_STAGE stage=%s uptime_ms=%llu free=%u minimum=%u largest=%u", stage,
                      static_cast<unsigned long long>(now),
                      static_cast<unsigned>(heap_caps_get_free_size(caps)),
                      static_cast<unsigned>(heap_caps_get_minimum_free_size(caps)),
                      static_cast<unsigned>(heap_caps_get_largest_free_block(caps)));
    ram_log.append(line, now);
}
void log_hcp_resources(uint64_t now, const GarageObservation& observation) {
    static uint64_t next{};
    if (now < next) return;
    next = now + 60000;
    char line[256]{};
    std::snprintf(
        line, sizeof(line),
        "HCP_DIAG_RESOURCES reset=%s free=%u minimum=%u largest=%u owner_stack=%u hcp_stack=%u",
        reset_name(esp_reset_reason()),
        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(
            heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(owner_stack_free()),
        static_cast<unsigned>(observation.stack_free_bytes));
    ram_log.append(line, now);
}
void sample_owner_stack() {
    const auto now = clock_ms();
    owner_heartbeat.store(static_cast<uint32_t>(now), std::memory_order_relaxed);
    owner_seen.store(true, std::memory_order_release);
    if (!last_stack_sample || now - last_stack_sample >= 1000) {
        owner_stack.store(uxTaskGetStackHighWaterMark(nullptr), std::memory_order_relaxed);
        last_stack_sample = now;
    }
}

static void collect_system_info(SystemInfo& system) {
    system.version          = esp_app_get_description()->version;
    system.board            = board::name;
    system.reset_reason     = reset_name(esp_reset_reason());
    system.elf_sha256       = elf_sha256;
    system.owner_seen       = owner_seen.load(std::memory_order_acquire);
    system.owner_stack_free = owner_stack.load(std::memory_order_relaxed);
    const auto owner_stamp  = owner_heartbeat.load(std::memory_order_relaxed);
    system.uptime_us        = static_cast<uint64_t>(esp_timer_get_time());
    system.uptime_ms        = system.uptime_us / 1000;
    system.free_internal    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    system.minimum_internal =
        heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    system.largest_internal =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    system.http_stack_free = uxTaskGetStackHighWaterMark(nullptr);
    system.owner_age_ms    = static_cast<uint32_t>(system.uptime_ms) - owner_stamp;
}

int send_report(httpd_req* request) {
    const auto observation = read_hcp_observation();
    SystemInfo system{};
    collect_system_info(system);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "X-Content-Type-Options", "nosniff");
    JsonWriter writer(
        [](void* context, const char* data, size_t bytes) {
            return !monitoring::http_expired() &&
                   httpd_resp_send_chunk(static_cast<httpd_req_t*>(context), data, bytes) == ESP_OK;
        },
        request);
    if (!write_report(writer, system, observation, crash, ram_log)) return ESP_FAIL;
    return monitoring::http_expired() ? ESP_FAIL : httpd_resp_send_chunk(request, nullptr, 0);
}

int send_mcp_report(httpd_req* request, const mcp::RpcId& id) {
    const auto observation = read_hcp_observation();
    SystemInfo system{};
    collect_system_info(system);

    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "X-Content-Type-Options", "nosniff");

    char head[mcp::kRpcIdJsonBytes + 128]{};
    char id_str[mcp::kRpcIdJsonBytes]{};
    if (mcp::emit_id(id_str, sizeof(id_str), id) < 0) return ESP_FAIL;
    const int hlen = std::snprintf(
        head, sizeof(head),
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"",
        id_str);
    if (hlen <= 0 || static_cast<size_t>(hlen) >= sizeof(head)) return ESP_FAIL;
    if (monitoring::http_expired() ||
        httpd_resp_send_chunk(request, head, static_cast<size_t>(hlen)) != ESP_OK)
        return ESP_FAIL;

    struct EscapingContext {
        httpd_req_t* req;
        char         buf[512]{};
        size_t       used{0};
        bool         ok{true};

        void flush() {
            if (!ok || used == 0) return;
            if (monitoring::http_expired() || httpd_resp_send_chunk(req, buf, used) != ESP_OK)
                ok = false;
            used = 0;
        }
        void put(char c) {
            if (!ok) return;
            if (used >= sizeof(buf)) flush();
            if (ok) buf[used++] = c;
        }
        void append(const char* data, size_t len) {
            for (size_t i = 0; i < len && ok; ++i) {
                const char c = data[i];
                if (c == '"' || c == '\\') {
                    put('\\');
                    put(c);
                } else if (c == '\n') {
                    put('\\');
                    put('n');
                } else if (c == '\r') {
                    put('\\');
                    put('r');
                } else if (c == '\t') {
                    put('\\');
                    put('t');
                } else if (static_cast<unsigned char>(c) < 0x20) {
                    char hex[7]{};
                    std::snprintf(hex, sizeof(hex), "\\u%04x",
                                  static_cast<unsigned>(static_cast<unsigned char>(c)));
                    for (int h = 0; hex[h] && ok; ++h) put(hex[h]);
                } else {
                    put(c);
                }
            }
        }
    } ctx{request, {}, 0, true};

    JsonWriter writer(
        [](void* context, const char* data, size_t bytes) {
            auto* c = static_cast<EscapingContext*>(context);
            c->append(data, bytes);
            return c->ok;
        },
        &ctx);

    if (!write_report(writer, system, observation, crash, ram_log)) return ESP_FAIL;
    ctx.flush();
    if (!ctx.ok) return ESP_FAIL;

    const char tail[] = "\"}],\"isError\":false}}";
    if (monitoring::http_expired() ||
        httpd_resp_send_chunk(request, tail, sizeof(tail) - 1) != ESP_OK)
        return ESP_FAIL;
    return monitoring::http_expired() ? ESP_FAIL : httpd_resp_send_chunk(request, nullptr, 0);
}
} // namespace supramatic::diagnostics
