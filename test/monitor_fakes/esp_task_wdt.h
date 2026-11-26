#pragma once
#include "esp_err.h"
#include <cstdint>
using esp_task_wdt_user_handle_t = void*;
struct esp_task_wdt_config_t {
    uint32_t timeout_ms{}, idle_core_mask{};
    bool     trigger_panic{};
};
esp_err_t esp_task_wdt_reconfigure(const esp_task_wdt_config_t*);
esp_err_t esp_task_wdt_init(const esp_task_wdt_config_t*);
esp_err_t esp_task_wdt_add_user(const char*, esp_task_wdt_user_handle_t*);
esp_err_t esp_task_wdt_reset_user(esp_task_wdt_user_handle_t);
