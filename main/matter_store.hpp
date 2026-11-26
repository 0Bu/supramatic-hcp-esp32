// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "logic/matter_handoff.hpp"
#include "esp_err.h"
namespace supramatic::matter_setup {
esp_err_t load_config(Config& config, bool& missing);
esp_err_t save_config(const Config& config);
} // namespace supramatic::matter_setup
