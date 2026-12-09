#pragma once
#include "esp_err.h"
#include <cstddef>
#include <cstdint>
inline constexpr size_t MDNS_NAME_BUF_LEN  = 65;
inline constexpr int    ESP_IPADDR_TYPE_V4 = 0;
struct mdns_ip_addr_t {
    struct {
        int type{};
        struct {
            struct {
                uint32_t addr{};
            } ip4;
        } u_addr;
    } addr;
    mdns_ip_addr_t* next{};
};
esp_err_t mdns_hostname_get(char*);
bool      mdns_hostname_exists(const char*);
esp_err_t mdns_delegate_hostname_add(const char*, const mdns_ip_addr_t*);
esp_err_t mdns_delegate_hostname_set_address(const char*, const mdns_ip_addr_t*);
esp_err_t mdns_delegate_hostname_remove(const char*);
bool      mdns_service_exists(const char*, const char*, const char*);
esp_err_t mdns_service_add(const char*, const char*, const char*, uint16_t, void*, size_t);
esp_err_t mdns_service_add_for_host(const char*, const char*, const char*, const char*, uint16_t,
                                    void*, size_t);
esp_err_t mdns_service_remove_for_host(const char*, const char*, const char*, const char*);
