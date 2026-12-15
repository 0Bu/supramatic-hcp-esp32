// SPDX-License-Identifier: MIT
#include "syslog_store.hpp"
#include "logic/setup_config.hpp"
#include "nvs.h"
#include <cstddef>
#include <cstring>

namespace supramatic::syslog {
namespace {
struct StoredV1 {
    uint32_t magic  = 0x534D534C;
    uint16_t schema = 1, bytes = sizeof(StoredV1);
    char     server[16]{};
    uint16_t port = 514, reserved{};
    uint32_t crc{};
};
static_assert(sizeof(StoredV1) == 32);

struct StoredV2 {
    uint32_t magic  = 0x534D534C;
    uint16_t schema = 2, bytes = sizeof(StoredV2);
    char     server[SERVER_BUFFER_SIZE]{};
    uint16_t port = 514, reserved{};
    uint32_t crc{};
};
static_assert(sizeof(StoredV2) == 144);

StoredV1 record_v1(const Config& config) {
    StoredV1 value{};
    std::memcpy(value.server, config.server, sizeof(value.server));
    value.port = config.port;
    value.crc =
        setup::config_crc(reinterpret_cast<const uint8_t*>(&value), offsetof(StoredV1, crc));
    return value;
}

StoredV2 record_v2(const Config& config) {
    StoredV2 value{};
    std::memcpy(value.server, config.server, sizeof(value.server));
    value.port = config.port;
    value.crc =
        setup::config_crc(reinterpret_cast<const uint8_t*>(&value), offsetof(StoredV2, crc));
    return value;
}
} // namespace
esp_err_t load_config(Config& config) {
    nvs_handle_t handle{};
    auto         error = nvs_open("sm_setup", NVS_READONLY, &handle);
    if (error == ESP_ERR_NVS_NOT_FOUND) {
        config = {};
        return ESP_OK;
    }
    if (error != ESP_OK) return error;
    StoredV1 stored_v1{};
    StoredV2 stored_v2{};
    size_t   bytes{};
    error              = nvs_get_blob(handle, "syslog", nullptr, &bytes);
    const bool missing = error == ESP_ERR_NVS_NOT_FOUND;
    if (missing) {
        error = ESP_OK;
    } else if (error == ESP_OK) {
        if (bytes == sizeof(stored_v1)) {
            error = nvs_get_blob(handle, "syslog", &stored_v1, &bytes);
            if (error == ESP_OK && bytes != sizeof(stored_v1)) error = ESP_ERR_INVALID_SIZE;
        } else if (bytes == sizeof(stored_v2)) {
            error = nvs_get_blob(handle, "syslog", &stored_v2, &bytes);
            if (error == ESP_OK && bytes != sizeof(stored_v2)) error = ESP_ERR_INVALID_SIZE;
        } else {
            error = ESP_ERR_INVALID_SIZE;
        }
    }
    nvs_close(handle);
    if (error != ESP_OK) return error;
    Config staged{};
    if (!missing) {
        if (bytes == sizeof(stored_v1)) {
            if (!std::memchr(stored_v1.server, 0, sizeof(stored_v1.server)))
                return ESP_ERR_INVALID_STATE;
            std::memcpy(staged.server, stored_v1.server, sizeof(stored_v1.server));
            staged.port         = stored_v1.port;
            const auto expected = record_v1(staged);
            if (!valid_config(staged) ||
                (staged.server[0] != '\0' && !is_ipv4_address(staged.server)) ||
                std::memcmp(&stored_v1, &expected, sizeof(stored_v1)) != 0)
                return ESP_ERR_INVALID_STATE;
        } else {
            std::memcpy(staged.server, stored_v2.server, sizeof(stored_v2.server));
            staged.port         = stored_v2.port;
            const auto expected = record_v2(staged);
            if (!valid_config(staged) || std::memcmp(&stored_v2, &expected, sizeof(stored_v2)) != 0)
                return ESP_ERR_INVALID_STATE;
        }
    }
    config = staged;
    return ESP_OK;
}
esp_err_t save_config(const Config& config) {
    if (!valid_config(config)) return ESP_ERR_INVALID_ARG;
    const bool   use_v1    = !config.server[0] || is_ipv4_address(config.server);
    const auto   stored_v1 = use_v1 ? record_v1(config) : StoredV1{};
    const auto   stored_v2 = use_v1 ? StoredV2{} : record_v2(config);
    nvs_handle_t handle{};
    auto         error = nvs_open("sm_setup", NVS_READWRITE, &handle);
    if (error != ESP_OK) return error;
    error = nvs_set_blob(handle, "syslog",
                         use_v1 ? static_cast<const void*>(&stored_v1)
                                : static_cast<const void*>(&stored_v2),
                         use_v1 ? sizeof(stored_v1) : sizeof(stored_v2));
    if (error == ESP_OK) error = nvs_commit(handle);
    nvs_close(handle);
    if (error != ESP_OK) return error;
    Config readback{};
    error = load_config(readback);
    if (error == ESP_OK &&
        (readback.port != config.port ||
         std::memcmp(readback.server, config.server, sizeof(config.server)) != 0))
        error = ESP_ERR_INVALID_STATE;
    return error;
}
} // namespace supramatic::syslog
