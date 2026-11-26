// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>

namespace hcp_reference {
// Independent neutral implementation of published HCP2 wire data. References:
// hkiam/HCPBridge@6017cafad1298d3e7905bbf50d14c54f0824c66c,
// HCPBridgeESP32/src/hciemulator.cpp; original dump2.txt and DuPas's UAP1 trace.
// No vendor source is compiled, and no production command/state code is linked.
enum class Kind : uint8_t { Ignored, BadCrc, Broadcast, Scan, Status, Empty, Transfer, Unknown };
struct Reply {
    Kind    kind{Kind::Ignored};
    uint8_t bytes[21]{};
    uint8_t size{};
};
inline uint16_t crc(const uint8_t* p, size_t n) {
    uint16_t value = 0xffff;
    for (size_t i = 0; i < n; ++i) {
        value ^= p[i];
        for (unsigned b = 0; b < 8; ++b) value = (value >> 1) ^ ((value & 1) ? 0xa001 : 0);
    }
    return value;
}
inline uint16_t word(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
inline Reply    respond(const uint8_t* p, size_t n) {
    Reply r;
    if (!p || n < 4 || n > 256) return r;
    if (crc(p, n)) {
        r.kind = Kind::BadCrc;
        return r;
    }
    if (p[0] == 0 && p[1] == 0x10 && n == 27 && word(p + 2) == 0x9d31 && word(p + 4) == 9 &&
        p[6] == 18) {
        r.kind = Kind::Broadcast;
        return r;
    }
    if (p[0] != 2) return r;
    r.kind = Kind::Unknown;
    if (p[1] != 0x17 || n < 17 || word(p + 2) != 0x9cb9 || word(p + 6) != 0x9c41) return r;
    const auto reads = word(p + 4), writes = word(p + 8);
    if (writes < 2 || writes > 3 || p[10] != writes * 2 || n != 13U + 2U * writes) return r;
    const auto command = p[12];
    if (reads == 5 && writes == 3 && command == 2) {
        r.kind      = Kind::Scan;
        r.size      = 15;
        r.bytes[6]  = 5;
        r.bytes[7]  = 0x04;
        r.bytes[8]  = 0x30;
        r.bytes[9]  = 0x10;
        r.bytes[10] = 0xff;
        r.bytes[11] = 0xa8;
        r.bytes[12] = 0x45;
    } else if (reads == 8 && writes == 2 && command == 3) {
        r.kind     = Kind::Status;
        r.size     = 21;
        r.bytes[6] = 1;
        // Every action/register remains zero. No public command input exists.
    } else if (reads == 2 && writes == 2) {
        if (command == 4 && p[13] == 0x17 && p[14] <= 1) {
            r.kind     = Kind::Transfer;
            r.bytes[6] = 0xfd;
        } else if (command == 0 || command == 3) {
            r.kind     = Kind::Empty;
            r.bytes[4] = 4;
        } else {
            return r; // Unverified transfers are recorded, never acknowledged.
        }
        r.size = 9;
    } else {
        return r;
    }
    r.bytes[0]          = 2;
    r.bytes[1]          = 0x17;
    r.bytes[2]          = static_cast<uint8_t>(reads * 2);
    r.bytes[3]          = r.kind == Kind::Transfer ? p[11] & 0x7f : p[11];
    r.bytes[5]          = command;
    const auto sum      = crc(r.bytes, r.size - 2);
    r.bytes[r.size - 2] = static_cast<uint8_t>(sum);
    r.bytes[r.size - 1] = static_cast<uint8_t>(sum >> 8);
    return r;
}
// Event boundaries, not CRC substring searching. Once any fragment is lost or
// exceeds the bound, drain through the next UART timeout without replying.
struct Assembly {
    uint8_t bytes[256]{};
    size_t  size{};
    bool    lost{};
    void    append(const uint8_t* p, size_t n) {
        if (!p || n > sizeof(bytes) - size) {
            lost = true;
            return;
        }
        for (size_t i = 0; i < n; ++i) bytes[size++] = p[i];
    }
    Reply finish() const { return lost ? Reply{} : respond(bytes, size); }
    void  reset() {
        size = 0;
        lost = false;
    }
};
} // namespace hcp_reference
