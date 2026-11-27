// SPDX-License-Identifier: AGPL-3.0-only
// Checked fixed-blob/readback seam following Tesla nvs_blob_load/config-store patterns.
#include "setup_store.hpp"
#include "nvs.h"
#include <cstring>
namespace supramatic::setup {
esp_err_t load_config(Config& config, bool& missing) {
    missing = false;
    nvs_handle_t handle{};
    esp_err_t    result = nvs_open("sm_setup", NVS_READONLY, &handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        missing = true;
        return ESP_OK;
    }
    if (result != ESP_OK) return result;
    size_t bytes = 0;
    result       = nvs_get_blob(handle, "config", nullptr, &bytes);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        missing = true;
        nvs_close(handle);
        return ESP_OK;
    }
    Config temporary{};
    if (result == ESP_OK && bytes != sizeof(temporary)) result = ESP_ERR_INVALID_SIZE;
    if (result == ESP_OK) {
        bytes  = sizeof(temporary);
        result = nvs_get_blob(handle, "config", &temporary, &bytes);
        if (result == ESP_OK && (bytes != sizeof(temporary) || !config_valid(temporary)))
            result = ESP_ERR_INVALID_STATE;
    }
    nvs_close(handle);
    if (result == ESP_OK) config = temporary;
    return result;
}
esp_err_t save_config(const Config& config) {
    if (!config_valid(config)) return ESP_ERR_INVALID_ARG;
    nvs_handle_t handle{};
    esp_err_t    result = nvs_open("sm_setup", NVS_READWRITE, &handle);
    if (result != ESP_OK) return result;
    result = nvs_set_blob(handle, "config", &config, sizeof(config));
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    if (result != ESP_OK) return result;
    Config readback{};
    bool   missing{};
    result = load_config(readback, missing);
    if (result == ESP_OK && (missing || std::memcmp(&config, &readback, sizeof(config)) != 0))
        result = ESP_ERR_INVALID_STATE;
    return result;
}
esp_err_t load_door_name(DoorCardName& name) {
    nvs_handle_t handle{};
    auto         result = nvs_open("sm_setup", NVS_READONLY, &handle);
    DoorCardName stored{};
    if (result == ESP_OK) {
        size_t bytes = stored.size();
        result       = nvs_get_blob(handle, "door_name", stored.data(), &bytes);
        nvs_close(handle);
        if (result == ESP_OK && bytes != stored.size()) return ESP_ERR_INVALID_SIZE;
    }
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        name = {};
        return ESP_OK;
    }
    if (result != ESP_OK) return result;
    if (!valid_door_name(stored)) return ESP_ERR_INVALID_STATE;
    name = stored;
    return ESP_OK;
}
esp_err_t save_door_name(const DoorCardName& name) {
    if (!valid_door_name(name)) return ESP_ERR_INVALID_ARG;
    nvs_handle_t handle{};
    auto         result = nvs_open("sm_setup", NVS_READWRITE, &handle);
    if (result != ESP_OK) return result;
    result = nvs_set_blob(handle, "door_name", name.data(), name.size());
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    if (result != ESP_OK) return result;
    DoorCardName readback{};
    result = load_door_name(readback);
    return result == ESP_OK && name != readback ? ESP_ERR_INVALID_STATE : result;
}
} // namespace supramatic::setup
