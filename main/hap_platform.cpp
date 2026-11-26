// SPDX-License-Identifier: AGPL-3.0-only
// Checked, isolated native HAP storage. The project owns Wi-Fi and factory reset.
#include "hap_backend.hpp"
#include <stddef.h>
#include "hap_platform_keystore.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_wifi.h"
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <initializer_list>
namespace {
std::atomic<bool> resetting{};
int               result(esp_err_t error) {
    if (error != ESP_OK) supramatic::hap_backend::storage_fault.store(true);
    return error == ESP_OK ? 0 : -1;
}
int read_result(esp_err_t error) { return error == ESP_ERR_NVS_NOT_FOUND ? -1 : result(error); }
esp_err_t open(const char* partition, const char* name, nvs_open_mode_t mode,
               nvs_handle_t* handle) {
    if (!partition || std::strcmp(partition, "nvs") || !name ||
        (std::strcmp(name, "hap_main") && std::strcmp(name, "hap_ctrl")))
        return ESP_ERR_NOT_ALLOWED;
    char isolated[16]{};
    std::snprintf(isolated, sizeof(isolated), "hk_%s", name);
    return nvs_open_from_partition("nvs", isolated, mode, handle);
}
} // namespace
extern "C" {
char* hap_platform_keystore_get_nvs_partition_name() { return strdup("nvs"); }
char* hap_platform_keystore_get_factory_nvs_partition_name() { return strdup("factory_data"); }
int   hap_platform_keystore_init_partition(const char* name, bool read_only) {
    if (read_only) return 0; // No factory data is needed: setup information comes from the owner.
    return result(name && !std::strcmp(name, "nvs") ? nvs_flash_init() : ESP_ERR_NOT_ALLOWED);
}
int hap_platform_keystore_get(const char* partition, const char* name, const char* key,
                              uint8_t* value, size_t* bytes) {
    if (partition && !std::strcmp(partition, "factory_data")) return -1;
    nvs_handle_t handle{};
    auto         error = open(partition, name, NVS_READONLY, &handle);
    if (error != ESP_OK) return read_result(error);
    error = nvs_get_blob(handle, key, value, bytes);
    nvs_close(handle);
    return read_result(error);
}
int hap_platform_keystore_set(const char* partition, const char* name, const char* key,
                              const uint8_t* value, const size_t bytes) {
    if (resetting.load()) return result(ESP_ERR_INVALID_STATE);
    if (!value || !bytes || bytes > 4096) return result(ESP_ERR_INVALID_SIZE);
    auto* readback = static_cast<uint8_t*>(std::malloc(bytes));
    if (!readback) return result(ESP_ERR_NO_MEM);
    nvs_handle_t handle{};
    auto         error = open(partition, name, NVS_READWRITE, &handle);
    if (error == ESP_OK) {
        error = nvs_set_blob(handle, key, value, bytes);
        if (error == ESP_OK) error = nvs_commit(handle);
        nvs_close(handle);
    }
    if (error == ESP_OK) {
        error = open(partition, name, NVS_READONLY, &handle);
        if (error == ESP_OK) {
            size_t size = bytes;
            error       = nvs_get_blob(handle, key, readback, &size);
            if (error == ESP_OK && (size != bytes || std::memcmp(value, readback, bytes)))
                error = ESP_ERR_INVALID_STATE;
            nvs_close(handle);
        }
    }
    volatile uint8_t* wipe = readback;
    for (size_t i = 0; i < bytes; ++i) wipe[i] = 0;
    std::free(readback);
    return result(error);
}
int hap_platform_keystore_delete(const char* partition, const char* name, const char* key) {
    if (resetting.load()) return result(ESP_ERR_INVALID_STATE);
    nvs_handle_t handle{};
    auto         error = open(partition, name, NVS_READWRITE, &handle);
    if (error != ESP_OK) return result(error);
    error = nvs_erase_key(handle, key);
    if (error == ESP_ERR_NVS_NOT_FOUND) error = ESP_OK;
    if (error == ESP_OK) error = nvs_commit(handle);
    nvs_close(handle);
    if (error == ESP_OK) {
        error = open(partition, name, NVS_READONLY, &handle);
        if (error == ESP_OK) {
            size_t bytes{};
            error = nvs_get_blob(handle, key, nullptr, &bytes) == ESP_ERR_NVS_NOT_FOUND
                        ? ESP_OK
                        : ESP_ERR_INVALID_STATE;
            nvs_close(handle);
        }
    }
    return result(error);
}
int hap_platform_keystore_delete_namespace(const char*, const char*) {
    // Only the project physical factory reset can erase namespaces.
    return result(ESP_ERR_NOT_ALLOWED);
}
int       hap_platfrom_keystore_erase_partition(const char*) { return result(ESP_ERR_NOT_ALLOWED); }
esp_err_t hap_wifi_is_provisioned(bool* provisioned) {
    if (!provisioned) return ESP_ERR_INVALID_ARG;
    *provisioned =
        true; // The project owns network provisioning; HAP only reports what is configured.
    return ESP_OK;
}
bool      hap_is_network_configured() { return true; }
void      hap_erase_network_info() { supramatic::hap_backend::storage_fault.store(true); }
esp_err_t hap_wifi_softap_start(char*) { return ESP_ERR_NOT_ALLOWED; }
esp_err_t hap_wifi_softap_stop() { return ESP_ERR_NOT_ALLOWED; }
esp_err_t hap_wifi_sta_connect(wifi_config_t*) { return ESP_ERR_NOT_ALLOWED; }
esp_err_t hap_wifi_sta_switch(wifi_config_t*) { return ESP_ERR_NOT_ALLOWED; }
}

namespace supramatic::hap_backend {
esp_err_t erase_platform_storage() {
    resetting.store(true);
    // These are the only writable native SDK namespaces. Do not touch legacy pairings.
    for (const char* name : {"hk_hap_ctrl", "hk_hap_main"}) {
        nvs_handle_t handle{};
        auto         error = nvs_open_from_partition("nvs", name, NVS_READWRITE, &handle);
        if (error != ESP_OK) return error;
        error = nvs_erase_all(handle);
        if (error == ESP_OK) error = nvs_commit(handle);
        nvs_close(handle);
        if (error != ESP_OK) return error;
        error = nvs_open_from_partition("nvs", name, NVS_READONLY, &handle);
        if (error != ESP_OK) return error;
        size_t entries{};
        error = nvs_get_used_entry_count(handle, &entries);
        nvs_close(handle);
        if (error != ESP_OK || entries) return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}
} // namespace supramatic::hap_backend
