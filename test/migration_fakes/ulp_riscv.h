#pragma once
#include <cstddef>
#include <cstdint>
#include "esp_err.h"
void      ulp_riscv_timer_stop();
void      ulp_riscv_reset();
esp_err_t ulp_riscv_run();
esp_err_t ulp_riscv_load_binary(const uint8_t*, size_t);
