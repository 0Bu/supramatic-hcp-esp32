// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
namespace supramatic::ulp::flash {
constexpr uint32_t start = 0x780000, bytes = 0x80000, chunk = 1024, sector = 4096, passes = 8;
enum State : uint32_t {
    Idle,
    Checking,
    Writing,
    Erasing,
    FinalCheck,
    Observing,
    Passed,
    Failed,
    Cleaning
};
enum Error : uint32_t {
    None,
    Interrupted,
    Integrity,
    Identity,
    Layout,
    Dirty,
    Continuity,
    Io,
    Deadline
};
enum class Readback { Erased, Occupied, Failed };
// Independent HP-only record; never part of the LP mailbox or update tickets.
// No default initializers: RTC_NOINIT must not acquire a C++ constructor.
struct Receipt {
    uint32_t magic, state, nonce, cookie;
    uint8_t  elf[32];
    uint32_t gap, status_before, last_status, scans, written, verified, erased;
    uint32_t pass, offset, restored, error, check;
};
static_assert(sizeof(Receipt) == 96 && std::is_trivial<Receipt>::value);
inline uint32_t checksum(const Receipt& r) {
    uint32_t    h = 2166136261U;
    const auto* p = reinterpret_cast<const uint8_t*>(&r);
    for (size_t i = 0; i < offsetof(Receipt, check); ++i) h = (h ^ p[i]) * 16777619U;
    return h;
}
inline bool valid(const Receipt& r) {
    return r.magic == 0x55465031 && r.nonce && r.cookie && r.state >= Checking &&
           r.state <= Cleaning && r.check == checksum(r);
}
inline bool active(const Receipt& r) {
    return (r.state >= Checking && r.state <= Observing) || r.state == Cleaning;
}
inline bool recoverable(const Receipt& r) {
    return valid(r) && r.state == Failed &&
           (r.error == Dirty || r.error == Interrupted || r.error == Continuity ||
            r.error == Deadline);
}
inline uint32_t pattern(uint32_t nonce, uint32_t pass, uint32_t offset) {
    return nonce ^ (pass * 0x9e3779b9U) ^ offset;
}
inline void fail(Receipt& r, Error why) {
    r.state = Failed;
    r.error = why;
}
inline void recover(Receipt& r, bool cold, const uint8_t* elf) {
    if (cold || r.magic != 0x55465031) {
        r = {};
        return;
    }
    if (!valid(r)) {
        fail(r, Integrity);
        return;
    }
    if (std::memcmp(r.elf, elf, sizeof(r.elf)))
        fail(r, Identity);
    else if (active(r))
        fail(r, Interrupted);
    r.check = checksum(r);
}
// One bounded flash operation per main-owner poll. A failure never runs cleanup.
class Transfer {
public:
    template <class Driver> void step(Receipt& r, uint64_t now, Driver& d) {
        if (!active(r)) return;
        if (!started_) {
            started_    = true;
            started_ms_ = now;
        }
        if (now < started_ms_ || now - started_ms_ > 300000) {
            fail(r, Deadline);
            return;
        }
        if (!d.alive(r)) {
            fail(r, Continuity);
            return;
        }
        if (!layout_) {
            if (!d.layout()) {
                fail(r, Layout);
                return;
            }
            layout_ = true;
        }
        if (r.state == Cleaning) {
            if (!d.erase(r)) {
                fail(r, Io);
                return;
            }
            r.offset += sector;
            if (r.offset == bytes) {
                r.offset = r.erased = 0;
                r.state             = Checking;
            }
        } else if (r.state == Checking || r.state == FinalCheck) {
            const auto readback = d.check_erased(r.offset);
            if (readback != Readback::Erased) {
                fail(r, r.state == Checking && readback == Readback::Occupied ? Dirty : Io);
                return;
            }
            r.offset += chunk;
            if (r.offset == bytes) {
                r.offset = 0;
                if (r.state == Checking)
                    r.state = Writing;
                else {
                    r.restored      = 1;
                    r.state         = Observing;
                    observe_ms_     = now;
                    observe_status_ = r.last_status;
                }
            }
        } else if (r.state == Writing) {
            if (!d.write(r)) {
                fail(r, Io);
                return;
            }
            r.offset += chunk;
            if (r.offset == bytes) {
                r.offset = 0;
                r.state  = Erasing;
            }
        } else if (r.state == Erasing) {
            if (!d.erase(r)) {
                fail(r, Io);
                return;
            }
            r.offset += sector;
            if (r.offset == bytes) {
                r.offset = 0;
                r.state  = ++r.pass == passes ? FinalCheck : Writing;
            }
        } else if (now - observe_ms_ >= 35000) {
            if (r.last_status - observe_status_ < 100 || r.written != bytes * passes ||
                r.verified != r.written || r.erased != r.written || !r.restored)
                fail(r, Continuity);
            else
                r.state = Passed;
        }
        if (active(r) && !d.alive(r)) fail(r, Continuity);
    }

private:
    bool     started_{}, layout_{};
    uint64_t started_ms_{}, observe_ms_{};
    uint32_t observe_status_{};
};
} // namespace supramatic::ulp::flash
