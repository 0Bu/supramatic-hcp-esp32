// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include "esp_http_server.h"

namespace supramatic::mcp {

esp_err_t handle_get(httpd_req_t* req);
esp_err_t handle_post(httpd_req_t* req);

} // namespace supramatic::mcp
