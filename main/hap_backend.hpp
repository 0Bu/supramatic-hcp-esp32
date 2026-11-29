// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "esp_err.h"
#include <atomic>
namespace supramatic::hap_backend {
extern std::atomic<bool> storage_fault;
bool                     ready();
void                     probe(); // Independent bounded callback completion probe.
unsigned                 paired();
const char*              serial();
esp_err_t                configure(const char* code, const char* setup_id);
esp_err_t                set_code(const char* code);
esp_err_t                unpair();
// Called by the physical factory reset only; normal updates never erase these namespaces.
esp_err_t erase();
esp_err_t erase_platform_storage();
} // namespace supramatic::hap_backend
