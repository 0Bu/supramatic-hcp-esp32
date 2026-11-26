// SPDX-License-Identifier: AGPL-3.0-only
// Execute the native HAP persistence boundary against failed init/commit/readback controls.
#include "hap_backend.hpp"
#include <stddef.h>
#include "hap_platform_keystore.h"
#include "nvs.h"
#include <cassert>
#include <cstring>
#include <map>
#include <string>
#include <vector>
namespace {
std::map<std::string, std::vector<uint8_t>> committed, pending;
std::map<unsigned, std::string>             handles;
unsigned                                    next_handle{}, commits{};
bool                                        bad_commit{}, bad_readback{};
int                                         init_error{};
std::string                                 opened;
std::string key(unsigned handle, const char* name) { return handles.at(handle) + "/" + name; }
} // namespace
extern "C" esp_err_t __real_nvs_open(const char* name, int, nvs_handle_t* handle) {
    opened           = name;
    *handle          = ++next_handle;
    handles[*handle] = name;
    return ESP_OK;
}
esp_err_t nvs_open_from_partition(const char* part, const char* name, int mode, nvs_handle_t* out) {
    assert(!std::strcmp(part, "nvs"));
    return __real_nvs_open(name, mode, out);
}
esp_err_t nvs_flash_init() { return init_error; }
esp_err_t nvs_set_blob(unsigned handle, const char* name, const void* value, size_t bytes) {
    const auto* data           = static_cast<const uint8_t*>(value);
    pending[key(handle, name)] = {data, data + bytes};
    return ESP_OK;
}
esp_err_t nvs_get_blob(unsigned handle, const char* name, void* out, size_t* bytes) {
    const auto found = committed.find(key(handle, name));
    if (found == committed.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (!out) {
        *bytes = found->second.size();
        return ESP_OK;
    }
    if (*bytes < found->second.size()) return ESP_ERR_INVALID_SIZE;
    *bytes = found->second.size();
    std::memcpy(out, found->second.data(), *bytes);
    if (bad_readback && *bytes) static_cast<uint8_t*>(out)[0] ^= 1;
    return ESP_OK;
}
esp_err_t nvs_erase_key(unsigned handle, const char* name) {
    pending[key(handle, name)] = {};
    return ESP_OK;
}
esp_err_t nvs_commit(unsigned) {
    ++commits;
    if (bad_commit) return ESP_FAIL;
    for (const auto& [name, data] : pending) {
        if (data.empty())
            committed.erase(name);
        else
            committed[name] = data;
    }
    pending.clear();
    return ESP_OK;
}
void nvs_close(unsigned handle) { handles.erase(handle); }
namespace supramatic::hap_backend {
std::atomic<bool> storage_fault{};
}
esp_err_t nvs_erase_all(nvs_handle_t) { return ESP_OK; }
esp_err_t nvs_get_used_entry_count(nvs_handle_t, size_t* count) {
    *count = 0;
    return ESP_OK;
}
int main() {
    using supramatic::hap_backend::storage_fault;
    committed["HAP/controllers"] = {91, 92};
    committed["sm_setup/config"] = {31, 32};
    const auto protected_data    = committed;
    storage_fault                = false;
    init_error                   = ESP_ERR_NVS_NO_FREE_PAGES;
    assert(hap_platform_keystore_init_partition("nvs", false) == -1 && storage_fault);
    assert(commits == 0 && committed == protected_data);
    init_error            = ESP_OK;
    storage_fault         = false;
    const uint8_t value[] = {1, 3, 7};
    assert(hap_platform_keystore_set("nvs", "hap_ctrl", "0", value, sizeof(value)) == 0);
    assert(opened == "hk_hap_ctrl" && !storage_fault && commits == 1);
    const auto saved = committed;
    bad_commit       = true;
    assert(hap_platform_keystore_set("nvs", "hap_ctrl", "1", value, sizeof(value)) == -1 &&
           storage_fault);
    assert(committed == saved);
    pending.clear();
    storage_fault = false;
    assert(hap_platform_keystore_delete("nvs", "hap_ctrl", "0") == -1 && storage_fault);
    assert(committed == saved);
    pending.clear();
    bad_commit    = false;
    storage_fault = false;
    bad_readback  = true;
    assert(hap_platform_keystore_set("nvs", "hap_ctrl", "1", value, sizeof(value)) == -1 &&
           storage_fault);
    bad_readback  = false;
    storage_fault = false;
    assert(hap_platform_keystore_delete("nvs", "hap_ctrl", "0") == 0 && !storage_fault);
    assert(!committed.count("hk_hap_ctrl/0"));
    assert(hap_platform_keystore_set("matter_nvs", "hap_ctrl", "0", value, sizeof(value)) == -1);
    assert(hap_platform_keystore_delete_namespace("nvs", "hap_ctrl") == -1);
    assert(committed.at("HAP/controllers") == protected_data.at("HAP/controllers"));
    assert(committed.at("sm_setup/config") == protected_data.at("sm_setup/config"));
    assert(handles.empty());
}
