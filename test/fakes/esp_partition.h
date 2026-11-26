#pragma once
#include "esp_err.h"
#include <cstddef>
#include <cstdint>
struct esp_partition_t {
    size_t   size;
    uint32_t address{};
    char     label[17]{};
};
inline constexpr int   ESP_PARTITION_TYPE_DATA             = 1;
inline constexpr int   ESP_PARTITION_SUBTYPE_DATA_COREDUMP = 3;
const esp_partition_t* esp_partition_find_first(int, int, const char*);
esp_err_t              esp_partition_read(const esp_partition_t*, size_t, void*, size_t);
