// SPDX-License-Identifier: MIT
#pragma once
#include "sdkconfig.h"
#include "logic/setup_config.hpp"
#include <cstddef>
#include <cstdint>

namespace supramatic::matter_setup {
#if CONFIG_SUPRAMATIC_MATTER_SETUP
bool        shared_mdns_hostname(char* output, size_t capacity);
bool        add_mdns_delegate_hostname(const char* hostname, uint32_t ipv4);
bool        repair_network(bool dhcp_only);
bool        start(bool wifi_configured);
void        probe();
bool        owns_network();
bool        http_start_ready();
bool        recovery_restart_required();
bool        take_credentials(setup::Credentials& credentials);
void        credentials_saved();
void        poll(bool storage_ok);
bool        erase();
const char* state();
const char* error_reason();
uint32_t    error_code();
bool        is_commissioned();
unsigned    fabric_count();
bool        is_commissioning_open();
bool        unpair();
bool        open_commissioning();
bool        get_pairing_codes(char* qr, size_t qr_cap, char* manual, size_t manual_cap);
#else
inline bool        add_mdns_delegate_hostname(const char*, uint32_t) { return false; }
inline void        probe() {}
inline bool        repair_network(bool) { return false; }
inline bool        start(bool) { return true; }
inline bool        owns_network() { return false; }
inline bool        http_start_ready() { return true; }
inline bool        recovery_restart_required() { return false; }
inline bool        take_credentials(setup::Credentials&) { return false; }
inline void        credentials_saved() {}
inline void        poll(bool) {}
inline bool        erase() { return true; }
inline const char* state() { return "disabled"; }
inline const char* error_reason() { return "none"; }
inline uint32_t    error_code() { return 0; }
inline bool        is_commissioned() { return false; }
inline unsigned    fabric_count() { return 0; }
inline bool        is_commissioning_open() { return false; }
inline bool        unpair() { return false; }
inline bool        open_commissioning() { return false; }
inline bool        get_pairing_codes(char*, size_t, char*, size_t) { return false; }
#endif
} // namespace supramatic::matter_setup
