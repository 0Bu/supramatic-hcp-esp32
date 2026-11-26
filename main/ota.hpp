// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "logic/ota_policy.hpp"
struct httpd_req;
namespace supramatic::ota {
void initialize(); // read boot state after HCP startup; never touch Wi-Fi/HomeKit NVS
void publish_health(const Health& health);
void poll(); // main owner, including recovery: probation, confirmation and scheduled reboot
bool busy();
// Exclusive fault recovery; never validates a pending image or bypasses ULP qualification.
bool try_fault_recovery();
bool fault_recovery_ready();
void request_monitor_abort();
bool try_management();
void end_management();
bool recovery_inhibits_motion();
struct ManagementGuard {
    bool locked;
    explicit ManagementGuard(bool needed) : locked(!needed || try_management()), needed_(needed) {}
    ~ManagementGuard() {
        if (locked && needed_) end_management();
    }
    explicit operator bool() const { return locked; }
    ManagementGuard(const ManagementGuard&)            = delete;
    ManagementGuard& operator=(const ManagementGuard&) = delete;

private:
    bool needed_;
};
using Authorized = bool (*)(const char* session);
int upload(httpd_req* request, const char* session, Authorized authorized);
int probe_hcp_pause(httpd_req* request, const char* session, Authorized authorized);
#ifdef SUPRAMATIC_HCP_ULP
int recover_boot_selection(httpd_req* request, const char* session, Authorized authorized);
int probe_ulp_restart(httpd_req* request, const char* session, Authorized authorized);
int send_ulp_restart_status(httpd_req* request);
int probe_ulp_flash(httpd_req* request, const char* session, Authorized authorized);
int send_ulp_flash_status(httpd_req* request);
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
void retire_kernel_restart_proof();
#endif
#endif
int send_status(httpd_req* request);
int build_status_json(char* buf, size_t cap);
} // namespace supramatic::ota
