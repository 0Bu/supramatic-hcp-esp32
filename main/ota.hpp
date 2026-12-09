// SPDX-License-Identifier: MIT
#pragma once
#include "logic/ota_policy.hpp"
struct httpd_req;
namespace supramatic::ota {
void initialize(); // read boot state after HCP startup; never touch Wi-Fi/HomeKit NVS
void publish_health(const Health& health);
void poll(); // main owner, including recovery: probation, confirmation and scheduled reboot
bool busy();
bool transfer_active() noexcept;
void begin_transfer_quiesce() noexcept;
void end_transfer_quiesce() noexcept;
struct TransferQuiesceGuard {
    TransferQuiesceGuard() noexcept { begin_transfer_quiesce(); }
    ~TransferQuiesceGuard() noexcept { end_transfer_quiesce(); }
    TransferQuiesceGuard(const TransferQuiesceGuard&)            = delete;
    TransferQuiesceGuard& operator=(const TransferQuiesceGuard&) = delete;
};
// Exclusive fault recovery; never validates a pending image, alters OTA proofs, or restarts without
// healthy live ULP bus continuity.
bool try_fault_recovery(const GarageObservation& observation);
bool fault_recovery_ready(const GarageObservation& observation);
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
struct StableInput {
    static constexpr int timeout = -2;
    void*                context;
    int (*read)(void*, uint8_t*,
                size_t); // Positive progress, zero EOF, timeout or other negative failure.
    void (*close)(void*);
};
struct StableImage {
    size_t                  size{};
    char                    version[32]{};
    std::array<uint8_t, 32> sha256{}, elf{};
};
#if defined(SUPRAMATIC_STABLE_OTA) && defined(SUPRAMATIC_HCP_ULP)
// Acquires activity=2 and confirmed ULP update inhibit after verifying a fresh stationary drive.
// Returns nullptr on success, or an error reason ("busy", "update_blocked") without holding
// inhibit.
const char* begin_stable_inhibit();
void        end_stable_inhibit();
// Takes ownership of input (and of the active stable inhibit when inhibit_held is true).
// True means verification succeeded and reboot is pending.
bool           install_stable(StableInput input, const StableImage& image, uint32_t nonce,
                              const char* session, Authorized authorized, bool inhibit_held = false);
bool           stream_probe_health();
const uint8_t* running_ulp_contract(); // 128 bytes from the trusted active descriptor.
#endif
int upload(httpd_req* request, const char* session, Authorized authorized);
int probe_hcp_pause(httpd_req* request, const char* session, Authorized authorized);
#ifdef SUPRAMATIC_HCP_ULP
int recover_boot_selection(httpd_req* request, const char* session, Authorized authorized);
int probe_ulp_restart(httpd_req* request, const char* session, Authorized authorized);
int send_ulp_restart_status(httpd_req* request, const char* restarted_session = nullptr);
int probe_ulp_flash(httpd_req* request, const char* session, Authorized authorized);
int send_ulp_flash_status(httpd_req* request);
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
void retire_kernel_restart_proof();
#endif
#endif
int send_status(httpd_req* request);
int build_status_json(char* buf, size_t cap);
} // namespace supramatic::ota
