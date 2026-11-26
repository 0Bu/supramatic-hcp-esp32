// SPDX-License-Identifier: AGPL-3.0-only
#include "matter_store.hpp"
#include "nvs.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace supramatic::matter_setup;
namespace {
std::vector<uint8_t> stored, staged;
esp_err_t            set_error{}, commit_error{}, read_error{};
unsigned             handles{};
Config               good() {
    Config config;
    config.passcode      = 27'841'359;
    config.discriminator = 1234;
    config.salt[0]       = 1;
    seal(config);
    return config;
}
} // namespace
esp_err_t nvs_open(const char* name, int, nvs_handle_t* handle) {
    assert(std::strcmp(name, "sm_matter") == 0);
    *handle = ++handles;
    return ESP_OK;
}
void      nvs_close(nvs_handle_t) { --handles; }
esp_err_t nvs_get_blob(nvs_handle_t, const char* key, void* output, size_t* size) {
    assert(std::strcmp(key, "config") == 0);
    if (read_error) return read_error;
    if (stored.empty()) return ESP_ERR_NVS_NOT_FOUND;
    if (!output) {
        *size = stored.size();
        return ESP_OK;
    }
    assert(*size >= stored.size());
    std::memcpy(output, stored.data(), stored.size());
    *size = stored.size();
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t, const char* key, const void* input, size_t size) {
    assert(std::strcmp(key, "config") == 0);
    if (set_error) return set_error;
    const auto* bytes = static_cast<const uint8_t*>(input);
    staged.assign(bytes, bytes + size);
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t) {
    if (commit_error) return commit_error;
    stored = staged;
    return ESP_OK;
}
int main() {
    Config config = good(), restored{};
    bool   missing{};
    assert(load_config(restored, missing) == ESP_OK && missing);
    assert(save_config(config) == ESP_OK && handles == 0);
    for (Mode mode : {Mode::Commissioning, Mode::Leaving, Mode::HomeKitOnly, Mode::Portal}) {
        config.mode = mode;
        seal(config);
        assert(save_config(config) == ESP_OK);
        assert(load_config(restored, missing) == ESP_OK && !missing && restored.mode == mode);
        assert(should_start(restored.mode) ==
               (mode == Mode::Commissioning || mode == Mode::Leaving));
    }
    // Legacy persisted states survive a write failure and are migrated by start().
    config.mode = Mode::Leaving;
    seal(config);
    assert(save_config(config) == ESP_OK);
    config.mode = Mode::HomeKitOnly;
    seal(config);
    commit_error = ESP_FAIL;
    assert(save_config(config) == ESP_FAIL);
    assert(load_config(restored, missing) == ESP_OK && restored.mode == Mode::Leaving);
    commit_error = ESP_OK;
    set_error    = ESP_FAIL;
    assert(save_config(config) == ESP_FAIL);
    set_error  = ESP_OK;
    read_error = ESP_FAIL;
    assert(save_config(config) == ESP_FAIL);
    read_error  = ESP_OK;
    auto before = restored;
    stored.back() ^= 1;
    assert(load_config(restored, missing) == ESP_ERR_INVALID_STATE);
    assert(std::memcmp(&before, &restored, sizeof(before)) == 0);
    stored.resize(sizeof(Config) + 1);
    assert(load_config(restored, missing) == ESP_ERR_INVALID_SIZE);
    for (uint32_t pin : {0U, 99'999'999U, 12'345'678U, 87'654'321U, 11'111'111U, 88'888'888U})
        assert(!passcode_valid(pin));
    config         = good();
    config.salt[0] = 0;
    seal(config);
    assert(!valid(config) && save_config(config) == ESP_ERR_INVALID_ARG);
    assert(handles == 0);
    std::puts("Matter handoff: authenticated gating, reboot states, isolated store and failed "
              "persistence passed");
}
