#pragma once
#include "esp_err.h"
#include <cstddef>
#include <cstdint>
using nvs_handle_t         = unsigned;
using nvs_open_mode_t      = int;
constexpr int NVS_READONLY = 0, NVS_READWRITE = 1;
esp_err_t     nvs_open_from_partition(const char*, const char*, int, nvs_handle_t*);
esp_err_t     nvs_get_blob(nvs_handle_t, const char*, void*, size_t*);
esp_err_t     nvs_set_blob(nvs_handle_t, const char*, const void*, size_t);
esp_err_t     nvs_erase_key(nvs_handle_t, const char*);
esp_err_t     nvs_commit(nvs_handle_t);
void          nvs_close(nvs_handle_t);
esp_err_t     nvs_erase_all(nvs_handle_t);

esp_err_t nvs_get_used_entry_count(nvs_handle_t, size_t*);
