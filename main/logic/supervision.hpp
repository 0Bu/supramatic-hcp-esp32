// SPDX-License-Identifier: AGPL-3.0-only
// Policies informed by tesla-key-esp32 (8e1273a) and daikin-altherma-esp32
// (9e20c1a). See docs/REUSE.md for attribution. No SDK or hardware assumptions.
#pragma once
#include <cstddef>
#include <initializer_list>
#include <cstdint>

namespace supramatic::monitoring {
enum class Service : uint8_t { Owner, Bus, Hap, Matter, Io, Supervisor, Count };
constexpr size_t   service_count = static_cast<size_t>(Service::Count);
constexpr uint32_t elapsed(uint32_t now, uint32_t then) { return now - then; }
constexpr uint32_t service_limit(Service service) {
    return service == Service::Owner || service == Service::Bus ? 5000 : 15000;
}
inline const char* name(Service service) {
    constexpr const char* names[]{"owner", "hcp", "hap", "matter", "io", "supervisor"};
    return static_cast<size_t>(service) < service_count ? names[static_cast<size_t>(service)]
                                                        : "unknown";
}
// Active OTA excuses transient low-heap peaks and clears the arming phase until OTA ends.
struct HeapWatch {
    bool     armed{};
    uint32_t since{};
    bool     observe(uint32_t now, uint32_t largest, bool ota_active = false) {
        if (ota_active || largest >= 8192) armed = false;
        if (ota_active) return false;
        if (!armed && largest < 4096) {
            armed = true;
            since = now;
        }
        return armed && elapsed(now, since) >= 300000;
    }
};
// A long sampling gap is not evidence of continuous health or continuous failure.
struct Continuity {
    bool     tracking{};
    uint32_t since{}, last{};
    bool     observe(uint32_t now, bool condition, uint32_t hold) {
        if (!condition || (tracking && elapsed(now, last) > 3000)) tracking = false;
        if (condition && !tracking) {
            tracking = true;
            since    = now;
        }
        last = now;
        return tracking && elapsed(now, since) >= hold;
    }
};
// A queued callback keeps its original ticket and deadline until completion.
// Rejected dispatch and late callbacks never count as service progress.
struct ProbeTicket {
    uint32_t generation{}, since{};
    bool     pending{};
    uint32_t begin(uint32_t now) {
        if (pending) return 0;
        if (++generation == 0) ++generation;
        since   = now;
        pending = true;
        return generation;
    }
    bool complete(uint32_t ticket) {
        if (!pending || ticket != generation) return false;
        pending = false;
        return true;
    }
    bool expired(uint32_t now) const { return pending && elapsed(now, since) >= 15000; }
};
struct RestartLedger {
    uint32_t magic{0x534D4857}, schema{1}, count{}, cause{}, check{};
};
inline uint32_t checksum(const RestartLedger& record) {
    uint32_t hash = 2166136261U;
    for (auto word : {record.magic, record.schema, record.count, record.cause}) {
        for (unsigned n = 0; n < 4; ++n) {
            hash = (hash ^ (word & 255U)) * 16777619U;
            word >>= 8U;
        }
    }
    return hash;
}
inline bool valid(const RestartLedger& record) {
    return record.magic == 0x534D4857 && record.schema == 1 && record.count <= 3 &&
           record.check == checksum(record);
}
inline bool charge(RestartLedger& record, uint32_t cause) {
    if (!valid(record) || record.count >= 3 || !cause) return false;
    ++record.count;
    record.cause = cause;
    record.check = checksum(record);
    return true;
}
// Zero is a real measured low-water mark, distinct from never sampled.
struct StackSample {
    bool     seen{};
    uint32_t minimum{};
};
struct HeapTrend {
    static constexpr unsigned capacity = 12;
    uint32_t                  free[capacity]{}, largest[capacity]{};
    unsigned                  count{}, next{};
    void                      append(uint32_t available, uint32_t block) {
        free[next]    = available;
        largest[next] = block;
        next          = (next + 1) % capacity;
        if (count < capacity) ++count;
    }
    int32_t change() const {
        if (count < 2) return 0;
        const unsigned first = count == capacity ? next : 0;
        return static_cast<int32_t>(free[(next + capacity - 1) % capacity]) -
               static_cast<int32_t>(free[first]);
    }
};
} // namespace supramatic::monitoring
