// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "logic/setup_config.hpp"
#include "esp_err.h"
namespace supramatic::setup {
esp_err_t load_config(Config& config, bool& missing);
esp_err_t save_config(const Config& config);
} // namespace supramatic::setup
