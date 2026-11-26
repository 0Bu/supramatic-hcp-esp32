#pragma once
#include "esp_err.h"
#include <cstddef>
#include <cstdint>
esp_err_t esp_flash_get_size(void*, uint32_t*);
esp_err_t esp_flash_get_physical_size(void*, uint32_t*);
esp_err_t esp_flash_read(void*, void*, uint32_t, uint32_t);
esp_err_t esp_flash_write(void*, const void*, uint32_t, uint32_t);
esp_err_t esp_flash_erase_region(void*, uint32_t, uint32_t);
