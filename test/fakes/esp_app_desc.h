#pragma once
#include <cstddef>
#include <cstdint>
struct esp_app_desc_t {
    char    version[32];
    uint8_t app_elf_sha256[32]{};
};
const esp_app_desc_t* esp_app_get_description();
void                  esp_app_get_elf_sha256(char*, size_t);
