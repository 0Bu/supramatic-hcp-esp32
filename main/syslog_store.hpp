// SPDX-License-Identifier: MIT
#pragma once
#include "logic/syslog_policy.hpp"
#include "esp_err.h"
namespace supramatic::syslog {
esp_err_t load_config(Config& config);
esp_err_t save_config(const Config& config);
} // namespace supramatic::syslog
