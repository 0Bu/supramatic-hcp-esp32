// SPDX-License-Identifier: MIT
#include "ota_release.hpp"
#include "ota_release_source.hpp"
#include "diagnostics.hpp"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

namespace supramatic::ota::release {
namespace {
using release_source::Offer;
enum class Phase { Idle, Checking, Available, Current, Error, Installing, Submitted };
constexpr const char* phases[]           = {"idle",  "checking",   "available", "current",
                                            "error", "installing", "submitted"};
constexpr uint32_t    memory_caps        = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
constexpr uint32_t    worker_stack       = 12288;
constexpr int64_t     offer_life_us      = 120000000;
constexpr size_t      probe_stream_bytes = 20480;
constexpr int64_t     probe_timeout_us   = 20000000;
struct State {
    Phase       phase{};
    Offer       offer{};
    int64_t     valid_until{};
    uint32_t    nonce{};
    const char* reason = "";
};
struct Job {
    char       session[33]{};
    Authorized authorized{};
    Offer      offer{};
    uint32_t   nonce{};
    bool       stream_probe{};
};
struct SourceCloser {
    StableInput& input;
    ~SourceCloser() { close(); }
    void close() {
        if (const auto release = input.close) {
            input.close = nullptr;
            release(input.context);
        }
    }
};
State        state;
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;

struct Heap {
    size_t free, largest;
    bool   sufficient(uint32_t extra = 0) const {
        return free >= heap_reserve_bytes + extra && largest >= largest_block_reserve_bytes;
    }
    bool sufficient_stream() const {
        return free >= stream_heap_reserve_bytes && largest >= stream_largest_block_reserve_bytes;
    }
};
Heap sample_heap() {
    return {heap_caps_get_free_size(memory_caps), heap_caps_get_largest_free_block(memory_caps)};
}
const char* memory_refused(const char* stage, const Heap& heap) {
    diagnostics::print("OTA stable=memory_refused stage=%s free=%u largest=%u\n", stage,
                       static_cast<unsigned>(heap.free), static_cast<unsigned>(heap.largest));
    return "insufficient_memory";
}
State snapshot() {
    portENTER_CRITICAL(&lock);
    const auto value = state;
    portEXIT_CRITICAL(&lock);
    return value;
}
void finish(Phase phase, uint32_t nonce, const Offer& offer = {}, const char* reason = "") {
    const auto until = phase == Phase::Available ? esp_timer_get_time() + offer_life_us : 0;
    portENTER_CRITICAL(&lock);
    state = {phase, offer, until, nonce, reason};
    portEXIT_CRITICAL(&lock);
}
int reply(httpd_req_t* request, const char* status, const char* body) {
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    if (std::strncmp(status, "503", 3) == 0) httpd_resp_set_hdr(request, "Connection", "close");
    const auto sent = httpd_resp_send(request, body, HTTPD_RESP_USE_STRLEN);
    return status[0] >= '4' ? ESP_FAIL : sent;
}
int failure(httpd_req_t* request, const char* status, const char* reason) {
    char body[80]{};
    std::snprintf(body, sizeof(body), "{\"ok\":false,\"reason\":\"%s\"}", reason);
    return reply(request, status, body);
}
void hex(char (&output)[65], const std::array<uint8_t, 32>& bytes) {
    constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < bytes.size(); ++i) {
        output[i * 2]     = digits[bytes[i] >> 4U];
        output[i * 2 + 1] = digits[bytes[i] & 15U];
    }
    output[64] = '\0';
}
bool header(httpd_req_t* request, const char* key, char* value, size_t size) {
    return httpd_req_get_hdr_value_len(request, key) == size - 1 &&
           httpd_req_get_hdr_value_str(request, key, value, size) == ESP_OK;
}
uint32_t install_nonce(httpd_req_t* request) {
    char value[9]{};
    if (!header(request, "X-ULP-Nonce", value, sizeof(value))) return 0;
    uint32_t nonce = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const char c = value[i];
        if (c >= '0' && c <= '9')
            nonce = (nonce << 4U) | static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f')
            nonce = (nonce << 4U) | static_cast<uint32_t>(c - 'a' + 10);
        else
            return 0;
    }
    return nonce;
}
class AcquiredManagement {
public:
    AcquiredManagement() noexcept {
        for (unsigned attempt = 0; !locked_ && !busy(); ++attempt) {
            locked_ = try_management();
            if (locked_ || attempt >= 25) break;
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    ~AcquiredManagement() noexcept {
        if (locked_) end_management();
    }
    explicit operator bool() const noexcept { return locked_; }
    AcquiredManagement(const AcquiredManagement&)            = delete;
    AcquiredManagement& operator=(const AcquiredManagement&) = delete;

private:
    bool locked_{};
};
class StableInhibitGuard {
public:
    StableInhibitGuard() = default;
    ~StableInhibitGuard() noexcept { release(); }
    const char* acquire() noexcept {
        if (held_) return nullptr;
        const auto* blocked = begin_stable_inhibit();
        if (!blocked) held_ = true;
        return blocked;
    }
    void release() noexcept {
        if (held_) {
            held_ = false;
            end_stable_inhibit();
        }
    }
    void release_ownership() noexcept { held_ = false; }
    StableInhibitGuard(const StableInhibitGuard&)            = delete;
    StableInhibitGuard& operator=(const StableInhibitGuard&) = delete;

private:
    bool held_{};
};
const char* worker_refusal(bool management_acquired, const Job& job, const char* stage) {
    if (!management_acquired) return "busy";
    if (!job.authorized(job.session)) return "session_expired";
    const auto heap = sample_heap();
    return heap.sufficient() ? nullptr : memory_refused(stage, heap);
}
void check_worker(const Job& job) {
    bool        newer = false;
    Offer       offer{};
    const auto* reason = [&]() -> const char* {
        const AcquiredManagement guard;
        if (const auto* blocked =
                worker_refusal(static_cast<bool>(guard), job, "check_before_fetch"))
            return blocked;
        return release_source::fetch_offer(offer, newer);
    }();
    if (reason)
        finish(Phase::Error, 0, {}, reason);
    else
        finish(newer ? Phase::Available : Phase::Current, 0, offer);
}
void install_worker(const Job& job) {
    if (!job.authorized(job.session)) {
        finish(Phase::Error, job.nonce, {}, "session_expired");
        return;
    }
    const auto pre_heap = sample_heap();
    if (!pre_heap.sufficient()) {
        finish(Phase::Error, job.nonce, {}, memory_refused("install_before_open", pre_heap));
        return;
    }
    StableInhibitGuard inhibit;
    if (const auto* blocked = inhibit.acquire()) {
        finish(Phase::Error, job.nonce, {}, blocked);
        return;
    }
    const TransferQuiesceGuard quiesce;
    if (!job.authorized(job.session)) {
        finish(Phase::Error, job.nonce, {}, "session_expired");
        return;
    }
    const auto heap_before_open = sample_heap();
    if (!heap_before_open.sufficient()) {
        finish(Phase::Error, job.nonce, {},
               memory_refused("install_before_open", heap_before_open));
        return;
    }
    StableInput source{};
    if (const auto* reason = release_source::open_image(job.offer, source)) {
        finish(Phase::Error, job.nonce, {}, reason);
        return;
    }
    const auto heap = sample_heap();
    if (!heap.sufficient_stream()) {
        source.close(source.context);
        finish(Phase::Error, job.nonce, {}, memory_refused("install_after_open", heap));
        return;
    }
    inhibit.release_ownership();
    if (install_stable(source, job.offer.image, job.nonce, job.session, job.authorized, true))
        finish(Phase::Submitted, job.nonce, job.offer);
    else
        finish(Phase::Error, job.nonce, {}, "install_rejected");
}
[[gnu::noinline]] const char* stream_probe_body(const Job& job, StableInput& source, size_t target,
                                                size_t& probed_out, size_t& min_free,
                                                size_t& min_largest) {
    const int64_t deadline       = esp_timer_get_time() + probe_timeout_us;
    size_t        probed         = 0;
    bool          checked_prefix = false;
    uint8_t       chunk[1024]{};
    while (probed < target) {
        if (!job.authorized(job.session)) return "session_expired";
        if (esp_timer_get_time() >= deadline) return "download_failed";
        const size_t want = std::min(sizeof(chunk), target - probed);
        const int    n    = source.read(source.context, chunk, want);
        if (n == StableInput::timeout) {
            if (esp_timer_get_time() >= deadline) return "download_failed";
            continue;
        }
        if (n <= 0 || static_cast<size_t>(n) > want) return "download_failed";
        probed += static_cast<size_t>(n);
        const auto heap = sample_heap();
        min_free        = std::min(min_free, heap.free);
        min_largest     = std::min(min_largest, heap.largest);
        if (!heap.sufficient_stream()) return memory_refused("probe_stream", heap);
        if (!checked_prefix && probed >= app_prefix_bytes) {
            checked_prefix = true;
            if (!stream_probe_health()) return "update_health";
        }
    }
    if (!stream_probe_health()) return "update_health";
    probed_out = probed;
    return nullptr;
}
void probe_worker(const Job& job) {
    if (!job.authorized(job.session)) {
        finish(Phase::Error, 0, {}, "session_expired");
        return;
    }
    const auto pre_heap = sample_heap();
    if (!pre_heap.sufficient()) {
        finish(Phase::Error, 0, {}, memory_refused("probe_before_open", pre_heap));
        return;
    }
    StableInhibitGuard inhibit;
    if (const auto* blocked = inhibit.acquire()) {
        finish(Phase::Error, 0, {}, blocked);
        return;
    }
    const TransferQuiesceGuard quiesce;
    if (!job.authorized(job.session)) {
        finish(Phase::Error, 0, {}, "session_expired");
        return;
    }
    const auto heap_before_open = sample_heap();
    if (!heap_before_open.sufficient()) {
        finish(Phase::Error, 0, {}, memory_refused("probe_before_open", heap_before_open));
        return;
    }
    StableInput source{};
    Offer       offer{};
    if (const auto* reason = release_source::open_archive_probe(offer, source)) {
        finish(Phase::Error, 0, {}, reason);
        return;
    }
    SourceCloser closer{source};
    auto         heap        = sample_heap();
    size_t       min_free    = heap.free;
    size_t       min_largest = heap.largest;
    if (!heap.sufficient_stream()) {
        closer.close();
        finish(Phase::Error, 0, {}, memory_refused("probe_after_open", heap));
        return;
    }
    const size_t target = std::min<size_t>(offer.image.size, probe_stream_bytes);
    size_t       probed = 0;
    if (const auto* error = stream_probe_body(job, source, target, probed, min_free, min_largest)) {
        closer.close();
        finish(Phase::Error, 0, {}, error);
        return;
    }
    closer.close();
    unsigned streak = 0;
    Heap     post{};
    for (unsigned attempt = 0;; ++attempt) {
        post   = sample_heap();
        streak = headroom_streak_next(
            streak, validation_stable_samples, static_cast<uint32_t>(post.free),
            static_cast<uint32_t>(post.largest), validation_heap_reserve_bytes,
            validation_largest_block_bytes);
        if (streak >= validation_stable_samples) break;
        if (attempt >= 24) {
            finish(Phase::Error, 0, {}, memory_refused("probe_after_close", post));
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    diagnostics::print("OTA stable=probe_ok version=%.31s bytes=%u min_free=%u min_largest=%u "
                       "post_free=%u post_largest=%u\n",
                       offer.image.version, static_cast<unsigned>(probed),
                       static_cast<unsigned>(min_free), static_cast<unsigned>(min_largest),
                       static_cast<unsigned>(post.free), static_cast<unsigned>(post.largest));
    finish(Phase::Current, 0, {}, "stream_probe_ok");
}
void worker(void* context) {
    {
        const std::unique_ptr<Job> job(static_cast<Job*>(context));
        try {
            if (job->nonce)
                install_worker(*job);
            else if (job->stream_probe)
                probe_worker(*job);
            else
                check_worker(*job);
        } catch (...) {
            finish(Phase::Error, job->nonce, {}, "internal_error");
        }
    }
    vTaskDelete(nullptr);
}
const char* stage_name(uint32_t nonce, bool stream_probe, const char* check_stage,
                       const char* probe_stage, const char* install_stage) {
    if (nonce) return install_stage;
    return stream_probe ? probe_stage : check_stage;
}
int start(httpd_req_t* request, const char* session, Authorized authorized, const State& previous,
          uint32_t nonce, bool stream_probe = false) {
    if (busy()) return failure(request, "409 Conflict", "busy");
    const auto heap = sample_heap();
    if (!heap.sufficient(worker_stack))
        return failure(request, "503 Service Unavailable",
                       memory_refused(stage_name(nonce, stream_probe, "check_enqueue",
                                                 "probe_enqueue", "install_enqueue"),
                                      heap));
    std::unique_ptr<Job> job(new (std::nothrow) Job);
    if (!job)
        return failure(
            request, "503 Service Unavailable",
            memory_refused(stage_name(nonce, stream_probe, "check_job", "probe_job", "install_job"),
                           sample_heap()));
    std::memcpy(job->session, session, sizeof(job->session));
    job->authorized   = authorized;
    job->offer        = previous.offer;
    job->nonce        = nonce;
    job->stream_probe = stream_probe;
    const auto now    = esp_timer_get_time();
    portENTER_CRITICAL(&lock);
    const bool occupied = state.phase == Phase::Checking || state.phase == Phase::Installing;
    const bool matched  = !nonce || (state.phase == Phase::Available && state.valid_until > now &&
                                    state.offer.manifest_sha == previous.offer.manifest_sha);
    if (!occupied && matched)
        state = {nonce ? Phase::Installing : Phase::Checking, {}, 0, nonce, ""};
    portEXIT_CRITICAL(&lock);
    if (occupied || !matched)
        return reply(request, "409 Conflict", R"({"ok":false,"reason":"busy"})");
    Job* context = job.release();
    if (xTaskCreate(worker, "release_ota", worker_stack, context, 2, nullptr) != pdPASS) {
        delete context;
        const auto* reason = memory_refused(
            stage_name(nonce, stream_probe, "check_task", "probe_task", "install_task"),
            sample_heap());
        finish(Phase::Error, nonce, {}, reason);
        return failure(request, "503 Service Unavailable", reason);
    }
    return reply(request, "202 Accepted", R"({"ok":true})");
}
} // namespace

int status(httpd_req_t* request) {
    const auto value = snapshot();
    char       id[65]{}, digest[65]{}, elf[65]{}, body[368]{};
    auto       phase = value.phase;
    if (phase == Phase::Available && value.valid_until <= esp_timer_get_time()) phase = Phase::Idle;
    const bool offered = phase == Phase::Available || phase == Phase::Submitted;
    if (offered) {
        hex(id, value.offer.manifest_sha);
        hex(digest, value.offer.image.sha256);
        hex(elf, value.offer.image.elf);
    }
    std::snprintf(body, sizeof(body),
                  "{\"state\":\"%s\",\"reason\":\"%s\",\"nonce\":%u,\"offer\":\"%s\","
                  "\"version\":\"%.31s\",\"sha256\":\"%s\",\"elf\":\"%s\",\"bytes\":%u}",
                  phases[static_cast<unsigned>(phase)], value.reason,
                  static_cast<unsigned>(value.nonce), id, offered ? value.offer.image.version : "",
                  digest, elf, offered ? static_cast<unsigned>(value.offer.image.size) : 0U);
    return reply(request, "200 OK", body);
}
int check(httpd_req_t* request, const char* session, Authorized authorized) {
    if (!authorized(session)) return failure(request, "403 Forbidden", "session_expired");
    if (request->content_len)
        return reply(request, "400 Bad Request", R"({"ok":false,"reason":"invalid_release"})");
    bool stream_probe = false;
    if (httpd_req_get_hdr_value_len(request, "X-OTA-Stream-Probe") > 0) {
        char flag[2]{};
        if (!header(request, "X-OTA-Stream-Probe", flag, sizeof(flag)) || flag[0] != '1')
            return reply(request, "400 Bad Request", R"({"ok":false,"reason":"invalid_release"})");
        stream_probe = true;
    }
    return start(request, session, authorized, {}, 0, stream_probe);
}
int install(httpd_req_t* request, const char* session, Authorized authorized) {
    if (!authorized(session)) return failure(request, "403 Forbidden", "session_expired");
    char       approval[7]{}, supplied[65]{}, expected[65]{};
    const auto nonce    = install_nonce(request);
    const auto previous = snapshot();
    hex(expected, previous.offer.manifest_sha);
    if (request->content_len || !nonce || previous.phase != Phase::Available ||
        !header(request, "X-Confirm-OTA", approval, sizeof(approval)) ||
        std::strcmp(approval, "UPDATE") != 0 ||
        !header(request, "X-OTA-Offer", supplied, sizeof(supplied)) ||
        std::strcmp(supplied, expected) != 0)
        return reply(request, "409 Conflict", R"({"ok":false,"reason":"invalid_release"})");
    return start(request, session, authorized, previous, nonce);
}
} // namespace supramatic::ota::release
