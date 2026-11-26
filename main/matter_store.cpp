// SPDX-License-Identifier: AGPL-3.0-only
// Checked fixed-blob/readback seam following Tesla nvs_blob_load/config-store patterns.
#include "matter_store.hpp"
#include "nvs.h"
#include <cstring>
namespace supramatic::matter_setup {
esp_err_t load_config(Config& config, bool& missing) {
    missing = false;
    nvs_handle_t handle{};
    esp_err_t    result = nvs_open("sm_matter", NVS_READONLY, &handle);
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
        if (result == ESP_OK && (bytes != sizeof(temporary) || !valid(temporary)))
            result = ESP_ERR_INVALID_STATE;
    }
    nvs_close(handle);
    if (result == ESP_OK) config = temporary;
    return result;
}
esp_err_t save_config(const Config& config) {
    if (!valid(config)) return ESP_ERR_INVALID_ARG;
    nvs_handle_t handle{};
    esp_err_t    result = nvs_open("sm_matter", NVS_READWRITE, &handle);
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
} // namespace supramatic::matter_setup
