// SPDX-License-Identifier: MIT
// Production fabric removal against a bounded CHIP fixture: it closes the commissioning window,
// deletes every fabric and never erases the Wi-Fi or HomeKit stores or restarts the CPU.
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

constexpr int CHIP_NO_ERROR = 0;

namespace chip {
struct FabricInfo {
    unsigned index{};
    unsigned GetFabricIndex() const { return index; }
};
struct FabricTable {
    std::vector<FabricInfo> entries;
    unsigned                deletes{};
    bool                    failing{};
    size_t                  FabricCount() const { return entries.size(); }
    const FabricInfo*       begin() const { return entries.data(); }
    int                     Delete(unsigned index) {
        ++deletes;
        if (failing) return 1;
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].GetFabricIndex() == index) {
                entries.erase(entries.begin() + static_cast<long>(i));
                return CHIP_NO_ERROR;
            }
        }
        return 1;
    }
};
struct CommissioningWindowManager {
    unsigned closed{};
    bool     fail_open{};
    bool     open{true};
    void     CloseCommissioningWindow() {
        ++closed;
        open = false;
    }
    bool IsCommissioningWindowOpen() const { return open; }
    int  OpenBasicCommissioningWindow(unsigned) {
        if (fail_open) return 1;
        open = true;
        return CHIP_NO_ERROR;
    }
};
struct Server {
    FabricTable                 table;
    CommissioningWindowManager  window;
    FabricTable&                GetFabricTable() { return table; }
    CommissioningWindowManager& GetCommissioningWindowManager() { return window; }
    static Server&              GetInstance() {
        static Server server;
        return server;
    }
};
namespace System::Clock {
unsigned Seconds32(unsigned seconds) { return seconds; }
} // namespace System::Clock
namespace DeviceLayer {
struct Platform {
    bool     busy{};
    unsigned busy_checks{};
    unsigned fail_attempts{};
    bool     TryLockChipStack() {
        ++busy_checks;
        if (fail_attempts > 0) {
            --fail_attempts;
            return false;
        }
        return !busy;
    }
    void UnlockChipStack() {}
};
Platform& PlatformMgr() {
    static Platform platform;
    return platform;
}
} // namespace DeviceLayer
} // namespace chip

namespace {
unsigned restarts{};
unsigned nvs_erases{};
} // namespace

void esp_restart() { ++restarts; }
int  nvs_flash_erase_partition(const char*) {
    ++nvs_erases;
    return 0;
}

inline uint32_t pdMS_TO_TICKS(uint32_t ms) { return ms; }
inline void     vTaskDelay(uint32_t) {}

namespace supramatic::matter_setup {
bool                  running = true;
std::atomic<bool>     fault{}, commissioned{}, commissioning_window_open{};
std::atomic<unsigned> fabrics{};
bool                  close_on_update{};
void                  update_pairing_codes() { commissioning_window_open.store(!close_on_update); }
#include "fabric_methods.inc"
} // namespace supramatic::matter_setup

using namespace supramatic::matter_setup;

namespace {
void reset() {
    auto& server = chip::Server::GetInstance();
    server.table.entries.clear();
    server.table.deletes = 0;
    server.table.failing = false;
    server.window.closed = 0;
    server.window.open   = true;
    commissioned         = true;
    fabrics.store(0);
    server.window.fail_open = false;
    close_on_update         = false;
    auto& platform          = chip::DeviceLayer::PlatformMgr();
    platform.busy           = false;
    platform.busy_checks    = 0;
    platform.fail_attempts  = 0;
    restarts                = 0;
    nvs_erases              = 0;
}

void add_fabrics(unsigned count) {
    auto& table = chip::Server::GetInstance().table;
    for (unsigned i = 1; i <= count; ++i) table.entries.push_back(chip::FabricInfo{i});
    fabrics.store(count);
}

void test_removes_every_fabric_once() {
    reset();
    add_fabrics(3);
    assert(chip::Server::GetInstance().table.FabricCount() == 3);
    assert(unpair());
    assert(fabrics.load() == 0);
    assert(chip::Server::GetInstance().table.FabricCount() == 0);
    assert(chip::Server::GetInstance().table.deletes == 3); // one delete per fabric, no retries
    assert(chip::Server::GetInstance().window.closed == 1);
    assert(!commissioned.load());
}

void test_empty_table_still_closes_the_window() {
    reset();
    assert(unpair());
    assert(chip::Server::GetInstance().table.deletes == 0);
    assert(chip::Server::GetInstance().window.closed == 1);
    assert(!commissioned.load());
}

void test_delete_failure_is_reported_not_retried() {
    reset();
    add_fabrics(2);
    chip::Server::GetInstance().table.failing = true;
    assert(!unpair());
    assert(chip::Server::GetInstance().table.deletes == 1); // stops at the first failed delete
    assert(chip::Server::GetInstance().table.FabricCount() == 2);
    assert(chip::Server::GetInstance().window.closed == 1);
    assert(commissioned.load());
}

// The handoff removes Matter identity only. Wi-Fi and native HomeKit configuration must survive
// and the owner decides when to restart, so this work never erases or restarts by itself.
void test_no_storage_erase_and_no_restart() {
    reset();
    add_fabrics(1);
    assert(unpair());
    assert(nvs_erases == 0 && restarts == 0);
    reset();
    add_fabrics(1);
    chip::Server::GetInstance().table.failing = true;
    assert(!unpair());
    assert(nvs_erases == 0 && restarts == 0);
}
} // namespace

int main() {
    test_removes_every_fabric_once();
    test_empty_table_still_closes_the_window();
    test_delete_failure_is_reported_not_retried();
    test_no_storage_erase_and_no_restart();
    reset();
    auto& window              = chip::Server::GetInstance().window;
    window.open               = false;
    window.fail_open          = true;
    commissioning_window_open = false;
    assert(!open_commissioning() && !commissioning_window_open);
    window.fail_open = false;
    assert(open_commissioning() && commissioning_window_open);

    // Transient CHIP lock contention recovers within bounded retries.
    reset();
    window.open                                    = false;
    commissioning_window_open                      = false;
    chip::DeviceLayer::PlatformMgr().fail_attempts = 2;
    assert(open_commissioning() && commissioning_window_open);
    assert(chip::DeviceLayer::PlatformMgr().busy_checks == 3);

    // Persistent CHIP lock contention fails bounded after 50 attempts.
    reset();
    window.open                           = false;
    commissioning_window_open             = false;
    chip::DeviceLayer::PlatformMgr().busy = true;
    assert(!open_commissioning() && !commissioning_window_open);
    assert(chip::DeviceLayer::PlatformMgr().busy_checks == 50);

    // Failure to populate/open the commissioning window propagates false.
    reset();
    window.open               = false;
    commissioning_window_open = false;
    close_on_update           = true;
    assert(!open_commissioning() && !commissioning_window_open);

    std::printf("matter fabric removal: all checks passed\n");
    return 0;
}
