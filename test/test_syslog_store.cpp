// SPDX-License-Identifier: AGPL-3.0-only
#include "syslog_store.hpp"
#include "nvs.h"
#include <cassert>
#include <cstring>
#include <vector>
#include <cstdio>
using namespace supramatic::syslog;
namespace {
std::vector<uint8_t> stored;
esp_err_t            open_error{}, set_error{}, commit_error{}, read_error{};
unsigned             opens{}, closes{}, sets{}, commits{};
bool                 mismatch{};
} // namespace
esp_err_t nvs_open(const char* name, int, nvs_handle_t* handle) {
    assert(std::strcmp(name, "sm_setup") == 0);
    if (open_error) return open_error;
    ++opens;
    *handle = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t handle) {
    assert(handle == 1);
    ++closes;
}
esp_err_t nvs_get_blob(nvs_handle_t handle, const char* key, void* data, size_t* bytes) {
    assert(handle == 1 && std::strcmp(key, "syslog") == 0);
    if (read_error) return read_error;
    if (stored.empty()) return ESP_ERR_NVS_NOT_FOUND;
    if (data) {
        assert(*bytes >= stored.size());
        std::memcpy(data, stored.data(), stored.size());
        if (mismatch) static_cast<uint8_t*>(data)[8] ^= 1;
    }
    *bytes = stored.size();
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t handle, const char* key, const void* data, size_t bytes) {
    assert(handle == 1 && std::strcmp(key, "syslog") == 0 && bytes == 32);
    ++sets;
    if (set_error) return set_error;
    stored.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + bytes);
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t handle) {
    assert(handle == 1);
    ++commits;
    return commit_error;
}
int main() {
    Config config;
    assert(load_config(config) == ESP_OK && !config.server[0] && sets == 0);
    open_error = ESP_ERR_NVS_NOT_FOUND;
    assert(load_config(config) == ESP_OK && sets == 0);
    open_error = ESP_OK;
    assert(parse_config("192.0.2.8", "5514", config));
    assert(save_config(config) == ESP_OK && sets == 1 && commits == 1);
    Config loaded;
    assert(load_config(loaded) == ESP_OK && std::strcmp(loaded.server, config.server) == 0 &&
           loaded.port == 5514);
    const auto before = loaded;
    stored.back() ^= 1;
    assert(load_config(loaded) == ESP_ERR_INVALID_STATE &&
           std::memcmp(&before, &loaded, sizeof(loaded)) == 0);
    stored.back() ^= 1;
    stored.push_back(0);
    assert(load_config(loaded) == ESP_ERR_INVALID_SIZE);
    stored.pop_back();
    set_error           = ESP_FAIL;
    const auto previous = commits;
    assert(save_config(config) == ESP_FAIL && commits == previous);
    set_error    = ESP_OK;
    commit_error = ESP_FAIL;
    assert(save_config(config) == ESP_FAIL);
    commit_error = ESP_OK;
    read_error   = ESP_FAIL;
    assert(save_config(config) == ESP_FAIL);
    read_error = ESP_OK;
    mismatch   = true;
    assert(save_config(config) == ESP_ERR_INVALID_STATE);
    mismatch   = false;
    open_error = ESP_FAIL;
    assert(load_config(loaded) == ESP_FAIL && save_config(config) == ESP_FAIL);
    open_error = ESP_OK;
    assert(opens == closes);
    assert(parse_config("", "514", config) && save_config(config) == ESP_OK &&
           load_config(loaded) == ESP_OK && !loaded.server[0]);
    std::puts("Syslog store: isolated key, compatible missing defaults, CRC/size validation, "
              "commit/readback errors and disable persistence passed");
}
