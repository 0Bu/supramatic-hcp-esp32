#pragma once
#include "esp_err.h"
#include <cstdint>
#include <cstddef>
using nvs_handle_t                 = uint32_t;
using nvs_handle                   = nvs_handle_t;
inline constexpr int NVS_READONLY  = 0;
inline constexpr int NVS_READWRITE = 1;
esp_err_t            nvs_open(const char*, int, nvs_handle_t*);
esp_err_t            nvs_get_u8(nvs_handle_t, const char*, uint8_t*);
esp_err_t            nvs_get_blob(nvs_handle_t, const char*, void*, size_t*);
esp_err_t            nvs_set_blob(nvs_handle_t, const char*, const void*, size_t);
esp_err_t            nvs_commit(nvs_handle_t);
esp_err_t            nvs_erase_all(nvs_handle_t);
esp_err_t            nvs_get_used_entry_count(nvs_handle_t, size_t*);
void                 nvs_close(nvs_handle_t);
