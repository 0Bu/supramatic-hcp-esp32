// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>

namespace supramatic::diagnostics {
// Passive evidence only. A checksum match neither identifies the protocol nor
// validates the opaque suffix, and must never authorize a response or command.
struct StartupAsciiEvidence {
    uint8_t bytes[31]{};
    uint8_t size{}, suffix_size{}, calculated{}, received{};
    bool    decoded{}, checksum_match{};
    uint8_t hcp1_expected_size{}, suffix_soh{}, suffix_lf{}, suffix_other{};
    bool    hcp1_length_match{};
};

inline uint8_t startup_crc8_candidate(const uint8_t* data, size_t size) {
    uint8_t crc = 0xf3;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = static_cast<uint8_t>((crc << 1U) ^ ((crc & 0x80U) ? 0x07U : 0U));
    }
    return crc;
}

inline StartupAsciiEvidence inspect_startup_ascii(const uint8_t* data, size_t size) {
    StartupAsciiEvidence result{};
    if (!data || size < 6 || size > 64 || data[0] != 0x02) return result;
    size_t end = 1;
    while (end < size && data[end] != 0x03) ++end;
    if (end == size || end < 5 || (end - 1) % 2) return result;
    for (size_t i = 1; i < end; ++i) {
        const auto c = data[i];
        unsigned   nibble;
        if (c >= '0' && c <= '9')
            nibble = c - '0';
        else if (c >= 'A' && c <= 'F')
            nibble = c - 'A' + 10;
        else if (c >= 'a' && c <= 'f')
            nibble = c - 'a' + 10;
        else
            return {};
        auto& byte = result.bytes[(i - 1) / 2];
        byte       = static_cast<uint8_t>((byte << 4U) | nibble);
    }
    result.size           = static_cast<uint8_t>((end - 1) / 2);
    result.suffix_size    = static_cast<uint8_t>(size - end - 1);
    result.received       = result.bytes[result.size - 1];
    result.calculated     = startup_crc8_candidate(result.bytes, result.size - 1);
    result.decoded        = true;
    result.checksum_match = result.calculated == result.received;
    // Compare only the inspected HCP1 length grammar, not protocol identity:
    // address + counter/length + payload + CRC. A CRC match alone is insufficient.
    result.hcp1_expected_size = static_cast<uint8_t>((result.bytes[1] & 0x0fU) + 3U);
    result.hcp1_length_match  = result.hcp1_expected_size == result.size;
    for (size_t i = end + 1; i < size; ++i) {
        if (data[i] == 1)
            ++result.suffix_soh;
        else if (data[i] == 10)
            ++result.suffix_lf;
        else
            ++result.suffix_other;
    }
    return result;
}
} // namespace supramatic::diagnostics
