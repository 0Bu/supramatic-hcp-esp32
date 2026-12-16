// SPDX-License-Identifier: MIT
#include "syslog_store.hpp"
#include "logic/setup_config.hpp"
#include "nvs.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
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
    assert(handle == 1 && std::strcmp(key, "syslog") == 0 && (bytes == 32 || bytes == 144));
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
           stored.size() == 32 && load_config(loaded) == ESP_OK && !loaded.server[0]);

    // V2 blob persistence for domain names (and max-length 127-char hostname).
    assert(parse_config("syslog.example.com", "1514", config));
    assert(save_config(config) == ESP_OK && stored.size() == 144);
    assert(load_config(loaded) == ESP_OK && std::strcmp(loaded.server, "syslog.example.com") == 0 &&
           loaded.port == 1514);
    stored.back() ^= 1;
    assert(load_config(loaded) == ESP_ERR_INVALID_STATE);
    stored.back() ^= 1;
    stored.push_back(0);
    assert(load_config(loaded) == ESP_ERR_INVALID_SIZE);
    stored.pop_back();

    const std::string max_domain = std::string(63, 'a') + "." + std::string(63, 'b');
    assert(parse_config(max_domain, "65535", config));
    assert(save_config(config) == ESP_OK && stored.size() == 144);
    assert(load_config(loaded) == ESP_OK && std::strcmp(loaded.server, max_domain.c_str()) == 0 &&
           loaded.port == 65535);

    // Reject a tampered V1 blob carrying a hostname instead of an IPv4 address.
    std::vector<uint8_t> v1_hostname(32, 0);
    const uint32_t       magic  = 0x534D534CU;
    const uint16_t       schema = 1, blob_bytes = 32, port = 514;
    std::memcpy(v1_hostname.data(), &magic, 4);
    std::memcpy(v1_hostname.data() + 4, &schema, 2);
    std::memcpy(v1_hostname.data() + 6, &blob_bytes, 2);
    std::memcpy(v1_hostname.data() + 8, "a.example", 9);
    std::memcpy(v1_hostname.data() + 24, &port, 2);
    const uint32_t v1_crc = supramatic::setup::config_crc(v1_hostname.data(), 28);
    std::memcpy(v1_hostname.data() + 28, &v1_crc, 4);
    stored = v1_hostname;
    assert(load_config(loaded) == ESP_ERR_INVALID_STATE);

    std::puts("Syslog store: isolated key, V1/V2 backward compatibility, CRC/size validation, "
              "commit/readback errors and disable persistence passed");
}
