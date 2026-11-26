// SPDX-License-Identifier: AGPL-3.0-only
#include "syslog_store.hpp"
#include "logic/setup_config.hpp"
#include "nvs.h"
#include <cstddef>
#include <cstring>

namespace supramatic::syslog {
namespace {
struct Stored {
    uint32_t magic  = 0x534D534C;
    uint16_t schema = 1, bytes = sizeof(Stored);
    char     server[16]{};
    uint16_t port = 514, reserved{};
    uint32_t crc{};
};
static_assert(sizeof(Stored) == 32);
Stored record(const Config& config) {
    Stored value{};
    std::memcpy(value.server, config.server, sizeof(value.server));
    value.port = config.port;
    value.crc  = setup::config_crc(reinterpret_cast<const uint8_t*>(&value), offsetof(Stored, crc));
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
    Stored stored{};
    size_t bytes{};
    error              = nvs_get_blob(handle, "syslog", nullptr, &bytes);
    const bool missing = error == ESP_ERR_NVS_NOT_FOUND;
    if (missing)
        error = ESP_OK;
    else {
        if (error == ESP_OK && bytes != sizeof(stored)) error = ESP_ERR_INVALID_SIZE;
        if (error == ESP_OK) error = nvs_get_blob(handle, "syslog", &stored, &bytes);
        if (error == ESP_OK && bytes != sizeof(stored)) error = ESP_ERR_INVALID_SIZE;
    }
    nvs_close(handle);
    if (error != ESP_OK) return error;
    Config staged{};
    if (!missing) {
        std::memcpy(staged.server, stored.server, sizeof(staged.server));
        staged.port         = stored.port;
        const auto expected = record(staged);
        if (!valid_config(staged) || std::memcmp(&stored, &expected, sizeof(stored)) != 0)
            return ESP_ERR_INVALID_STATE;
    }
    config = staged;
    return ESP_OK;
}
esp_err_t save_config(const Config& config) {
    if (!valid_config(config)) return ESP_ERR_INVALID_ARG;
    const auto   stored = record(config);
    nvs_handle_t handle{};
    auto         error = nvs_open("sm_setup", NVS_READWRITE, &handle);
    if (error != ESP_OK) return error;
    error = nvs_set_blob(handle, "syslog", &stored, sizeof(stored));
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
