// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace supramatic::utf8 {
struct Scalar {
    uint32_t value{};
    size_t   bytes{};
};

// Decode one scalar and reject overlong encodings, surrogates and out-of-range values.
inline Scalar first(std::string_view text) noexcept {
    if (text.empty()) return {};
    const auto lead = static_cast<unsigned char>(text.front());
    if (lead < 0x80) return {lead, 1};
    const size_t bytes = lead >= 0xc2 && lead <= 0xdf   ? 2
                         : lead >= 0xe0 && lead <= 0xef ? 3
                         : lead >= 0xf0 && lead <= 0xf4 ? 4
                                                        : 0;
    if (!bytes || text.size() < bytes) return {};
    constexpr uint32_t minimum[] = {0, 0, 0x80, 0x800, 0x10000};
    uint32_t           value     = lead & (0x7fU >> bytes);
    for (size_t i = 1; i < bytes; ++i) {
        const auto next = static_cast<unsigned char>(text[i]);
        if ((next & 0xc0) != 0x80) return {};
        value = (value << 6U) | (next & 0x3fU);
    }
    if (value < minimum[bytes] || (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff)
        return {};
    return {value, bytes};
}
} // namespace supramatic::utf8
