// SPDX-License-Identifier: MIT
#include "ota_release_source.hpp"
#include "diagnostics.hpp"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/sha256.h"
#include "mbedtls/ssl.h"
#include "sdkconfig.h"
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <ctime>
#include <memory>
#include <new>
#include <strings.h>

#if !CONFIG_MBEDTLS_CERTIFICATE_BUNDLE || !CONFIG_MBEDTLS_HAVE_TIME_DATE
#error "Stable OTA requires a CA bundle and X.509 validity date checks"
#endif

extern const uint8_t ota_public_key[] asm("_binary_ota_public_key_txt_start");

namespace supramatic::ota::release_source {
namespace {
constexpr char    host[]         = "0bu.github.io";
constexpr char    project[]      = "supramatic-hcp-esp32";
constexpr char    locator_path[] = "/supramatic-hcp-esp32/stable.json";
constexpr char    clock_server[] = "time.cloudflare.com";
constexpr size_t  header_bytes   = 4096;
constexpr size_t  index_bytes    = 4096;
constexpr size_t  signature_len  = 384; // RSA-3072.
constexpr int64_t http_us        = 5'000'000;
constexpr int64_t check_us       = 16'000'000;
constexpr int64_t image_us       = 300'000'000;
constexpr int64_t read_us        = 750'000;
constexpr int     sync_ms        = 5'000;

constexpr char time_unavailable[]       = "time_unavailable";
constexpr char release_unavailable[]    = "release_unavailable";
constexpr char invalid_release[]        = "invalid_release";
constexpr char update_blocked[]         = "update_blocked";
constexpr char ulp_migration_required[] = "ulp_migration_required";
constexpr char download_failed[]        = "download_failed";

bool clock_ready() {
    // Reject a reset/uninitialized clock before opening a TLS connection.
    const auto now = std::time(nullptr);
    return now >= 1767225600 && now < 4102444800LL; // 2026 through 2099.
}

bool sync_clock() {
    if (clock_ready()) return true;
    const esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(clock_server);
    if (esp_netif_sntp_init(&config) != ESP_OK) return false;
    const bool synced = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(sync_ms)) == ESP_OK;
    esp_netif_sntp_deinit();
    return synced && clock_ready();
}

bool same_header(std::string_view left, std::string_view right) {
    return left.size() == right.size() && strncasecmp(left.data(), right.data(), left.size()) == 0;
}

std::string_view trim_header(std::string_view value) {
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

bool body_length(std::string_view headers, size_t limit, size_t& length) {
    const auto first_end = headers.find("\r\n");
    const auto status    = headers.substr(0, first_end);
    if ((status.substr(0, 12) != "HTTP/1.1 200" && status.substr(0, 12) != "HTTP/1.0 200") ||
        (status.size() > 12 && status[12] != ' ') || first_end == std::string_view::npos)
        return false;
    headers.remove_prefix(first_end + 2);
    length = 0;
    while (!headers.empty()) {
        const auto end   = headers.find("\r\n");
        const auto line  = headers.substr(0, end);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || !colon || line.find_first_of(" \t") < colon)
            return false;
        const auto key   = line.substr(0, colon);
        const auto value = trim_header(line.substr(colon + 1));
        if (same_header(key, "transfer-encoding") || same_header(key, "content-range") ||
            (same_header(key, "content-encoding") && !same_header(value, "identity")))
            return false;
        if (same_header(key, "content-length")) {
            if (length || value.empty()) return false;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), length);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || !length ||
                length > limit)
                return false;
        }
        if (end == std::string_view::npos) break;
        headers.remove_prefix(end + 2);
    }
    return length != 0;
}

// The socket is nonblocking after the handshake. A monotonic deadline bounds slow responses.
class HttpBody {
public:
    ~HttpBody() {
        if (tls_) esp_tls_conn_destroy(tls_);
    }
    HttpBody()                           = default;
    HttpBody(const HttpBody&)            = delete;
    HttpBody& operator=(const HttpBody&) = delete;

    bool open(const char* path, size_t limit, int64_t deadline) {
        if (!clock_ready() || esp_timer_get_time() >= deadline) return false;
        tls_ = esp_tls_init();
        if (!tls_) return false;
        esp_tls_cfg_t config{};
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.common_name       = host;
        config.skip_common_name  = false;
        config.non_block         = true;
        config.timeout_ms =
            static_cast<int>(std::max<int64_t>(1, (deadline - esp_timer_get_time()) / 1000));
        config.tls_version = ESP_TLS_VER_TLS_1_2;
        int connected{};
        while (!connected && esp_timer_get_time() < deadline) {
            connected = esp_tls_conn_new_async(host, sizeof(host) - 1, 443, &config, tls_);
            if (!connected && esp_timer_get_time() < deadline) vTaskDelay(1);
        }
        // The SDK's initial DNS lookup is synchronous. Discard late results before sending HTTP.
        if (connected != 1 || esp_timer_get_time() >= deadline ||
            esp_tls_get_conn_sockfd(tls_, &socket_) != ESP_OK || socket_ < 0 ||
            socket_ >= FD_SETSIZE)
            return false;

        const char* cache =
            std::string_view(path) == locator_path ? "Cache-Control: no-cache\r\n" : "";
        char      request[256];
        const int length = std::snprintf(request, sizeof(request),
                                         "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
                                         "Accept-Encoding: identity\r\n%s\r\n",
                                         path, host, cache);
        if (length <= 0 || static_cast<size_t>(length) >= sizeof(request)) return false;
        size_t sent{};
        while (sent < static_cast<size_t>(length)) {
            const int progress = io(request + sent, length - sent, true, deadline);
            if (progress <= 0) return false;
            sent += static_cast<size_t>(progress);
        }

        buffer_.reset(new (std::nothrow) uint8_t[header_bytes]);
        if (!buffer_) return false;
        size_t scan{};
        while (buffered_ < header_bytes) {
            const int progress =
                io(buffer_.get() + buffered_, header_bytes - buffered_, false, deadline);
            if (progress <= 0) return false;
            buffered_ += static_cast<size_t>(progress);
            const std::string_view bytes(reinterpret_cast<const char*>(buffer_.get()), buffered_);
            const auto             end = bytes.find("\r\n\r\n", scan);
            if (end != std::string_view::npos) {
                position_ = end + 4;
                if (bytes.substr(0, end).find('\0') != std::string_view::npos) return false;
                if (!body_length(bytes.substr(0, end), limit, remaining_) ||
                    buffered_ - position_ > remaining_)
                    return false;
                if (position_ == buffered_) buffer_.reset();
                return true;
            }
            scan = buffered_ > 3 ? buffered_ - 3 : 0;
        }
        return false;
    }

    size_t size() const { return remaining_; }

    int read(uint8_t* data, size_t length, int64_t deadline) {
        if (!remaining_) return 0;
        if (!length) return -1;
        if (esp_timer_get_time() >= deadline) return StableInput::timeout;
        length = std::min(length, remaining_);
        if (position_ < buffered_) {
            const size_t count = std::min(length, buffered_ - position_);
            std::memcpy(data, buffer_.get() + position_, count);
            position_ += count;
            remaining_ -= count;
            if (position_ == buffered_) buffer_.reset();
            return static_cast<int>(count);
        }
        const int count = io(data, length, false, deadline);
        if (count <= 0) return count == StableInput::timeout ? StableInput::timeout : -1;
        remaining_ -= static_cast<size_t>(count);
        return count;
    }

    void start_transfer() { finish_ = esp_timer_get_time() + image_us; }

    static int read_image(void* context, uint8_t* data, size_t length) {
        auto&      body = *static_cast<HttpBody*>(context);
        const auto now  = esp_timer_get_time();
        if (now >= body.finish_) return -1;
        return body.read(data, length, std::min(body.finish_, now + read_us));
    }

    static void close_image(void* context) { delete static_cast<HttpBody*>(context); }

private:
    int io(void* data, size_t size, bool transmit, int64_t deadline) {
        while (esp_timer_get_time() < deadline) {
            const auto result = transmit ? esp_tls_conn_write(tls_, data, size)
                                         : esp_tls_conn_read(tls_, data, size);
            if (result == MBEDTLS_ERR_SSL_TIMEOUT) return StableInput::timeout;
            if (result != MBEDTLS_ERR_SSL_WANT_READ && result != MBEDTLS_ERR_SSL_WANT_WRITE)
                return result >= 0 && static_cast<size_t>(result) <= size ? static_cast<int>(result)
                                                                          : -1;

            const int64_t left = deadline - esp_timer_get_time();
            if (left <= 0) return StableInput::timeout;
            fd_set ready;
            FD_ZERO(&ready);
            FD_SET(socket_, &ready);
            timeval timeout{};
            timeout.tv_sec     = static_cast<decltype(timeout.tv_sec)>(left / 1'000'000);
            timeout.tv_usec    = static_cast<decltype(timeout.tv_usec)>(left % 1'000'000);
            const bool writing = result == MBEDTLS_ERR_SSL_WANT_WRITE;
            const int  status  = select(socket_ + 1, writing ? nullptr : &ready,
                                      writing ? &ready : nullptr, nullptr, &timeout);
            if (status == 0) return StableInput::timeout;
            if (status < 0) return -1;
        }
        return StableInput::timeout;
    }

    esp_tls_t*                 tls_{};
    int                        socket_{-1};
    std::unique_ptr<uint8_t[]> buffer_;
    size_t                     buffered_{}, position_{}, remaining_{};
    int64_t                    finish_{};
};

bool get(const char* path, uint8_t* output, size_t limit, size_t& length, int64_t deadline) {
    const auto request_deadline = std::min(deadline, esp_timer_get_time() + http_us);
    auto       body             = std::unique_ptr<HttpBody>(new (std::nothrow) HttpBody);
    if (!body || !body->open(path, limit, request_deadline)) return false;
    length = body->size();
    for (size_t offset = 0; offset < length;) {
        const int count = body->read(output + offset, length - offset, request_deadline);
        if (count <= 0) return false;
        offset += static_cast<size_t>(count);
    }
    return true;
}

using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
Json parse_json(const uint8_t* data, size_t length) {
    const std::string_view view(reinterpret_cast<const char*>(data), length);
    // The producer emits literal ASCII fields. Reject embedded C-string terminators, including
    // escaped ones, before cJSON can truncate a value such as a version or pathname.
    if (view.find('\0') != std::string_view::npos || view.find("\\u0000") != std::string_view::npos)
        return Json(nullptr, cJSON_Delete);
    Json root(cJSON_ParseWithLengthOpts(view.data(), view.size() + 1, nullptr, true), cJSON_Delete);
    if (!cJSON_IsObject(root.get())) return Json(nullptr, cJSON_Delete);
    for (const auto* item = root->child; item; item = item->next)
        if (cJSON_GetObjectItemCaseSensitive(root.get(), item->string) != item)
            return Json(nullptr, cJSON_Delete);
    return root;
}

std::string_view text(const cJSON* root, const char* key) {
    const auto* item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(item) ? std::string_view(item->valuestring) : std::string_view{};
}

int number(const cJSON* root, const char* key) {
    const auto* item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsNumber(item) && item->valuedouble == item->valueint ? item->valueint : -1;
}

bool digest(std::string_view hex, std::array<uint8_t, 32>& bytes) {
    if (hex.size() != bytes.size() * 2) return false;
    for (size_t i = 0; i < bytes.size(); ++i) {
        const auto* start = hex.data() + i * 2;
        if (hex.substr(i * 2, 2).find_first_not_of("0123456789abcdef") != std::string_view::npos)
            return false;
        unsigned   value{};
        const auto parsed = std::from_chars(start, start + 2, value, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != start + 2) return false;
        bytes[i] = static_cast<uint8_t>(value);
    }
    return true;
}

bool verified_signature(const std::array<uint8_t, 32>& hash, const uint8_t* signature) {
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    const bool verified =
        mbedtls_pk_parse_public_key(
            &key, ota_public_key, std::strlen(reinterpret_cast<const char*>(ota_public_key)) + 1) ==
            0 &&
        mbedtls_pk_get_type(&key) == MBEDTLS_PK_RSA && mbedtls_pk_get_bitlen(&key) == 3072 &&
        mbedtls_rsa_rsassa_pss_verify_ext(mbedtls_pk_rsa(key), MBEDTLS_MD_SHA256, hash.size(),
                                          hash.data(), MBEDTLS_MD_SHA256, 32, signature) == 0;
    mbedtls_pk_free(&key);
    return verified;
}

bool stable(std::string_view value) {
    const auto parsed = version(value);
    return parsed.valid && parsed.channel == ReleaseChannel::Stable;
}

std::string_view trim_json_start(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    return first == std::string_view::npos ? std::string_view{} : value.substr(first);
}

std::string_view locator_version(std::string_view locator) {
    // The unsigned locator has one field and a canonical version string.
    for (const std::string_view part : {"{", "\"version\"", ":", "\""}) {
        locator = trim_json_start(locator);
        if (locator.substr(0, part.size()) != part) return {};
        locator.remove_prefix(part.size());
    }
    const auto end = locator.find('"');
    if (end == std::string_view::npos) return {};
    auto suffix = trim_json_start(locator.substr(end + 1));
    if (suffix.empty() || suffix.front() != '}' || !trim_json_start(suffix.substr(1)).empty())
        return {};
    return locator.substr(0, end);
}

bool version_path(char (&path)[112], std::string_view release, const char* filename) {
    if (!stable(release)) return false;
    const int count = std::snprintf(path, sizeof(path), "/%s/versions/%.*s/%s", project,
                                    static_cast<int>(release.size()), release.data(), filename);
    return count > 0 && static_cast<size_t>(count) < sizeof(path);
}

bool app_filename(char (&filename)[64], std::string_view release) {
    if (!stable(release)) return false;
    const int count = std::snprintf(filename, sizeof(filename), "%s-%.*s.bin", project,
                                    static_cast<int>(release.size()), release.data());
    return count > 0 && static_cast<size_t>(count) < sizeof(filename);
}

const char* retrieve_offer(Offer& offer, bool& newer, bool allow_not_newer = false) {
    offer               = {};
    newer               = false;
    const auto deadline = esp_timer_get_time() + check_us;
    char       release[sizeof(offer.image.version)]{};
    {
        std::array<uint8_t, 129> locator{};
        size_t                   length{};
        if (!get(locator_path, locator.data(), locator.size() - 1, length, deadline))
            return release_unavailable;
        const auto value = locator_version({reinterpret_cast<const char*>(locator.data()), length});
        if (!stable(value)) return invalid_release;
        std::memcpy(release, value.data(), value.size());
    }

    const auto* description = esp_app_get_description();
    const auto  current     = description
                                  ? version(field(reinterpret_cast<const uint8_t*>(description->version),
                                                  sizeof(description->version)))
                                  : Version{};
    if (!current.valid) {
        diagnostics::print("OTA stable=update_blocked reason=invalid_running_version\n");
        return update_blocked;
    }

    char path[112];
    auto index = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[index_bytes + 1]);
    std::array<uint8_t, signature_len> signature{};
    size_t                             index_size{}, signature_size{};
    if (!index || !version_path(path, release, "ota-artifact.json") ||
        !get(path, index.get(), index_bytes, index_size, deadline) ||
        !version_path(path, release, "ota-artifact.sig") ||
        !get(path, signature.data(), signature.size(), signature_size, deadline))
        return release_unavailable;
    // Both TLS connections are closed before parsing the key and doing RSA verification.
    index[index_size] = '\0';
    if (signature_size != signature.size() ||
        mbedtls_sha256(index.get(), index_size, offer.manifest_sha.data(), 0) != 0 ||
        !verified_signature(offer.manifest_sha, signature.data()))
        return invalid_release;

    const auto root = parse_json(index.get(), index_size);
    if (!root) return invalid_release;
    char                    filename[64];
    const int               size = number(root.get(), "bytes");
    std::array<uint8_t, 32> advertised_ulp{}, active_ulp{};
    if (!app_filename(filename, release) || text(root.get(), "file") != filename ||
        text(root.get(), "version") != release || text(root.get(), "channel") != "stable" ||
        text(root.get(), "project") != project || text(root.get(), "profile") != "homekit_matter" ||
        text(root.get(), "board") != "atoms3_lite_a131" || text(root.get(), "transport") != "ulp" ||
        number(root.get(), "schema") != 1 || number(root.get(), "rtc_schema") != 2 || size < 8192 ||
        static_cast<size_t>(size) > slot_bytes ||
        !digest(text(root.get(), "sha256"), offer.image.sha256) ||
        !digest(text(root.get(), "elf_sha256"), offer.image.elf) ||
        !digest(text(root.get(), "ulp_contract_sha256"), advertised_ulp))
        return invalid_release;

    const bool is_newer = version(release).part > current.part;
    if (!allow_not_newer && !is_newer) return nullptr;
    const auto* resident = running_ulp_contract();
    if (!resident || mbedtls_sha256(resident, 128, active_ulp.data(), 0) != 0) {
        diagnostics::print("OTA stable=update_blocked reason=missing_ulp_contract release=%s\n",
                           release);
        return update_blocked;
    }
    if (advertised_ulp != active_ulp) {
        diagnostics::print("OTA stable=ulp_migration_required release=%s "
                           "active=%02x%02x%02x%02x advertised=%02x%02x%02x%02x\n",
                           release, active_ulp[0], active_ulp[1], active_ulp[2], active_ulp[3],
                           advertised_ulp[0], advertised_ulp[1], advertised_ulp[2],
                           advertised_ulp[3]);
        return ulp_migration_required;
    }

    offer.image.size = static_cast<size_t>(size);
    std::memcpy(offer.image.version, release, sizeof(release));
    newer = is_newer;
    return nullptr;
}
} // namespace

const char* fetch_offer(Offer& offer, bool& newer) {
    if (!sync_clock()) {
        offer = {};
        newer = false;
        return time_unavailable;
    }
    return retrieve_offer(offer, newer);
}

const char* open_image(const Offer& offer, StableInput& input) {
    input = {};
    if (!clock_ready()) return time_unavailable;
    Offer latest{};
    bool  newer{};
    if (const auto* error = retrieve_offer(latest, newer)) return error;
    const auto expected_version =
        field(reinterpret_cast<const uint8_t*>(offer.image.version), sizeof(offer.image.version));
    if (!newer || expected_version != latest.image.version ||
        offer.manifest_sha != latest.manifest_sha || offer.image.size != latest.image.size ||
        offer.image.sha256 != latest.image.sha256 || offer.image.elf != latest.image.elf)
        return invalid_release;

    char filename[64], path[112];
    if (!app_filename(filename, expected_version) ||
        !version_path(path, expected_version, filename))
        return invalid_release;
    auto body = std::unique_ptr<HttpBody>(new (std::nothrow) HttpBody);
    if (!body || !body->open(path, offer.image.size, esp_timer_get_time() + http_us) ||
        body->size() != offer.image.size)
        return download_failed;
    body->start_transfer();
    input = {body.release(), HttpBody::read_image, HttpBody::close_image};
    return nullptr;
}

const char* open_archive_probe(Offer& offer, StableInput& input) {
    offer = {};
    input = {};
    if (!sync_clock()) return time_unavailable;
    bool newer{};
    if (const auto* error = retrieve_offer(offer, newer, true)) return error;
    (void)newer;
    const auto release_version =
        field(reinterpret_cast<const uint8_t*>(offer.image.version), sizeof(offer.image.version));
    char filename[64], path[112];
    if (!app_filename(filename, release_version) || !version_path(path, release_version, filename))
        return invalid_release;
    auto body = std::unique_ptr<HttpBody>(new (std::nothrow) HttpBody);
    if (!body || !body->open(path, offer.image.size, esp_timer_get_time() + http_us) ||
        body->size() != offer.image.size)
        return download_failed;
    body->start_transfer();
    input = {body.release(), HttpBody::read_image, HttpBody::close_image};
    return nullptr;
}
} // namespace supramatic::ota::release_source
