// SPDX-License-Identifier: AGPL-3.0-only
// Neutral HCP2 personality follows the project's GPL-3.0 ESPHome-derived responder.
// Reference fd902a646ac2b0cfa5650edc1b2d16740135f009; see docs/REUSE.md.
// There is no motion/lamp intent API: action registers are always zero.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "probe.h"
static inline uint16_t poc_u16(const uint8_t* p) { return (uint16_t)((p[0] << 8U) | p[1]); }
static inline void     poc_put(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8U);
    p[1] = (uint8_t)v;
}
static inline uint16_t poc_crc(const uint8_t* p, size_t n) {
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (uint16_t)((crc >> 1U) ^ ((crc & 1U) ? 0xa001U : 0U));
    }
    return crc;
}
static inline uint16_t poc_crc_step(uint16_t crc, uint8_t byte) {
    static const uint16_t nibble[16] = {0x0000, 0xcc01, 0xd801, 0x1400, 0xf001, 0x3c00,
                                        0x2800, 0xe401, 0xa001, 0x6c00, 0x7800, 0xb401,
                                        0x5000, 0x9c01, 0x8801, 0x4400};
    crc ^= byte;
    crc = (uint16_t)((crc >> 4U) ^ nibble[crc & 15U]);
    return (uint16_t)((crc >> 4U) ^ nibble[crc & 15U]);
}
// Only call for an admitted request with a positive neutral reply length.
static inline unsigned poc_poll_kind(const uint8_t* p) {
    if (poc_u16(p + 4) == 5) return POC_POLL_SCAN;
    if (poc_u16(p + 4) == 8 && poc_u16(p + 8) <= 2 && (poc_u16(p + 11) & 255U) == 3)
        return POC_POLL_STATUS;
    return POC_POLL_NONE;
}
// The envelope observed before RTU on E4 B1. Its payload/checksum semantics are
// unknown. The byte-timed capture establishes an ASCII envelope and a variable SOH
// train before RTU; recognize framing only, within the existing RX buffer bound.
static inline int poc_startup_envelope(const uint8_t* p, size_t n) {
    if (!p || n < 12 || n > 256 || p[0] != 2 || p[9] != 3 || p[10] != 10) return 0;
    for (unsigned i = 1; i <= 8; ++i)
        if (!((p[i] >= '0' && p[i] <= '9') || (p[i] >= 'A' && p[i] <= 'F'))) return 0;
    for (unsigned i = 11; i < n; ++i)
        if (p[i] != 1) return 0;
    return 1;
}
// Caller has checked the complete ADU CRC; this keeps broadcast handling bounded.
static inline int poc_neutral_checked(const uint8_t* p, size_t n, uint8_t* out, size_t cap) {
    if (!p || n < 4 || n > 256) return -2;
    if (p[0] != 0 && p[0] != 2) return -3;
    if ((p[0] == 0 && p[1] != 0x10) || (p[0] == 2 && p[1] != 0x17)) return -4;
    if (p[0] == 0 && p[1] == 0x10) {
        if (n < 11) return -2;
        const uint16_t q = poc_u16(p + 4);
        return poc_u16(p + 2) == 0x9d31 && q > 0 && q <= 9 && p[6] == 2 * q && n == 9U + p[6] ? 0
                                                                                              : -2;
    }
    if (p[0] != 2 || p[1] != 0x17 || n < 15) return -2;
    const uint16_t rq = poc_u16(p + 4), wq = poc_u16(p + 8);
    if (poc_u16(p + 2) != 0x9cb9 || poc_u16(p + 6) != 0x9c41 || (rq != 2 && rq != 5 && rq != 8) ||
        wq == 0 || wq > 9 || p[10] != 2 * wq || n != 13U + p[10] || !out || cap < 5U + 2U * rq)
        return -2;
    const uint16_t word = poc_u16(p + 11); // before output writes, permitting aliasing
    out[0]              = 2;
    out[1]              = 0x17;
    out[2]              = (uint8_t)(2 * rq);
    for (unsigned i = 0; i < rq; ++i) poc_put(out + 3 + 2 * i, 0);
    poc_put(out + 3, (uint16_t)((word & 0xff00U) | (rq == 2 ? 4U : 0U)));
    poc_put(out + 5, (uint16_t)((word << 8U) | (rq == 8 ? 1U : rq == 5 ? 5U : 0U)));
    if (rq == 5) {
        poc_put(out + 7, 0x0430);
        poc_put(out + 9, 0x10ff);
        poc_put(out + 11, 0xa845);
    }
    const size_t   size = 5U + 2U * rq;
    const uint16_t crc  = poc_crc(out, size - 2);
    out[size - 2]       = (uint8_t)crc;
    out[size - 1]       = (uint8_t)(crc >> 8U);
    return (int)size;
}
// Reply bytes, 0 broadcast, -1 CRC, -2 malformed, -3 foreign, -4 unsupported.
static inline int poc_neutral(const uint8_t* p, size_t n, uint8_t* out, size_t cap) {
    if (!p || n < 4 || n > 256) return -2;
    if (poc_crc(p, n - 2) != (uint16_t)(p[n - 2] | (p[n - 1] << 8U))) return -1;
    return poc_neutral_checked(p, n, out, cap);
}

// The caller permits quarantine only on the first received frame, before known
// RTU. Neither a scan nor a main CPU restart reopens it. It never makes a reply.
static inline int poc_classify(const uint8_t* p, size_t n, uint8_t* out, size_t cap,
                               uint16_t residue, unsigned quarantine_closed) {
    if (!p || n < 4 || n > 256) return -2;
    if (!quarantine_closed && poc_startup_envelope(p, n)) return -5;
    if (residue) return -1;
    return poc_neutral_checked(p, n, out, cap);
}
