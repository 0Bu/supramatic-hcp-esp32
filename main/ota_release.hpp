// SPDX-License-Identifier: MIT
#pragma once
#include "ota.hpp"

namespace supramatic::ota::release {
int status(httpd_req* request);
int check(httpd_req* request, const char* session, Authorized authorized);
int install(httpd_req* request, const char* session, Authorized authorized);
} // namespace supramatic::ota::release
