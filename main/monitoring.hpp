// SPDX-License-Identifier: MIT
#pragma once
#include "logic/supervision.hpp"
namespace supramatic {
struct GarageObservation;
}
namespace supramatic::diagnostics {
class JsonWriter;
}
namespace supramatic::monitoring {
#if defined(ESP_PLATFORM) || defined(SUPRAMATIC_MONITOR_RUNTIME_TEST)
void start();         // Independent fixed-storage tasks; never reinitializes an active monitor.
void storage_ready(); // Setup owner, after NVS initialization. Never erases a namespace.
void maintenance();   // Setup owner; checked healthy-budget retirement under the OTA guard.
void beat(Service service, bool sample_stack = false);
void bus_progress(
    const GarageObservation& observation); // Sole HCP worker; atomic publication only.
void expect(Service service);
void fault(Service service); // Does not fabricate a successful heartbeat.
void network_up(bool up);    // Event callback: atomics only.
bool service_fault();
bool probation_ready(); // All required services completed real work with measured stack reserve.
bool http_expired();
bool inhibited();
bool degraded();
void recovery_tick(const GarageObservation& observation); // Sole HCP owner, nonblocking inhibit
                                                          // handshake before checked reset.
void report(diagnostics::JsonWriter& out);
struct HttpOperation {
    explicit HttpOperation(bool ota);
    ~HttpOperation();
    HttpOperation(const HttpOperation&)            = delete;
    HttpOperation& operator=(const HttpOperation&) = delete;
    bool           expired() const;

private:
    uint32_t ticket{};
};
#else
// Host adapter fixtures exercise their production units without scheduling RTOS services.
inline void start() {}
inline void storage_ready() {}
inline void maintenance() {}
inline void beat(Service, bool = false) {}
inline void bus_progress(const GarageObservation&) {}
inline void expect(Service) {}
inline void fault(Service) {}
inline void network_up(bool) {}
inline bool http_expired() { return false; }
inline bool service_fault() { return false; }
inline bool probation_ready() { return true; }
inline bool inhibited() { return false; }
inline bool degraded() { return false; }
inline void recovery_tick(const GarageObservation&) {}
inline void report(diagnostics::JsonWriter&) {}
struct HttpOperation {
    explicit HttpOperation(bool) {}
    bool expired() const { return false; }
};
#endif
} // namespace supramatic::monitoring
