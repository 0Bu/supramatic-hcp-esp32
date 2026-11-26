// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "esp_err.h"
#include <cstdint>
using esp_ping_handle_t = void*;
struct ip_addr_t {
    uint32_t addr;
};
#define IP_ADDR4(out, a, b, c, d)                                                                  \
    ((out)->addr = uint32_t(a) | (uint32_t(b) << 8) | (uint32_t(c) << 16) | (uint32_t(d) << 24))
struct esp_ping_callbacks_t {
    void* cb_args{};
    void (*on_ping_success)(esp_ping_handle_t, void*){};
    void (*on_ping_timeout)(esp_ping_handle_t, void*){};
    void (*on_ping_end)(esp_ping_handle_t, void*){};
};
struct esp_ping_config_t {
    uint32_t  count{}, interval_ms{}, timeout_ms{}, data_size{};
    int       tos{}, ttl{};
    ip_addr_t target_addr{};
    uint32_t  task_stack_size{}, task_prio{}, interface{};
};
#define ESP_PING_DEFAULT_CONFIG()                                                                  \
    esp_ping_config_t {}
esp_err_t esp_ping_new_session(const esp_ping_config_t*, const esp_ping_callbacks_t*,
                               esp_ping_handle_t*);
esp_err_t esp_ping_start(esp_ping_handle_t);
esp_err_t esp_ping_stop(esp_ping_handle_t);
esp_err_t esp_ping_delete_session(esp_ping_handle_t);
