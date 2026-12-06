#pragma once
#include "esp_err.h"
#include <cstddef>
#include <cstdint>
struct esp_core_dump_summary_t {
    uint32_t exc_pc;
    char     exc_task[16];
    uint8_t  app_elf_sha256[65];
    struct {
        uint32_t bt[16];
        uint32_t depth;
        bool     corrupted;
    } exc_bt_info;
};
esp_err_t esp_core_dump_image_check();
esp_err_t esp_core_dump_image_get(size_t*, size_t*);
esp_err_t esp_core_dump_get_summary(esp_core_dump_summary_t*);
