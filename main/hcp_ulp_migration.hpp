// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "ulp/migration.hpp"
struct httpd_req;
namespace supramatic {
class UlpHcpBus;
namespace ulp_migration {
void initialize();
bool allows(const ulp::Contract& contract, uint32_t cookie);
bool motion_allowed();
bool busy();
void run_pending(UlpHcpBus& bus); // sole HCP worker only
void poll_management();           // main owner only
int  status_json(char* output, size_t capacity);
int  probe(httpd_req* request, const char* session, bool (*authorized)(const char*));
} // namespace ulp_migration
} // namespace supramatic
