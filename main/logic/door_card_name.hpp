// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include "utf8.hpp"
#include <array>
#include <cstring>
#include <string_view>

namespace supramatic::setup {
inline constexpr size_t door_name_max_bytes = 48;
using DoorCardName                          = std::array<char, door_name_max_bytes + 1>;

inline bool name_space(uint32_t scalar) noexcept {
    return scalar == 0x20 || scalar == 0xa0 || scalar == 0x1680 ||
           (scalar >= 0x2000 && scalar <= 0x200a) || scalar == 0x202f || scalar == 0x205f ||
           scalar == 0x3000 || scalar == 0xfeff;
}

inline bool normalize_door_name(std::string_view input, DoorCardName& name) noexcept {
    size_t first = 0, last = 0;
    for (size_t offset = 0; offset < input.size();) {
        const auto s = utf8::first(input.substr(offset));
        if (!s.bytes || s.value < 0x20 || (s.value >= 0x7f && s.value <= 0x9f) ||
            s.value == 0x2028 || s.value == 0x2029)
            return false;
        if (!name_space(s.value)) {
            if (!last) first = offset;
            last = offset + s.bytes;
        }
        offset += s.bytes;
    }
    const size_t length = last - first;
    if (length > door_name_max_bytes) return false;
    DoorCardName normalized{};
    if (length) std::memcpy(normalized.data(), input.data() + first, length);
    name = normalized;
    return true;
}

inline bool valid_door_name(const DoorCardName& name) noexcept {
    const auto*  end = static_cast<const char*>(std::memchr(name.data(), '\0', name.size()));
    DoorCardName normalized{};
    return end &&
           normalize_door_name({name.data(), static_cast<size_t>(end - name.data())}, normalized) &&
           name == normalized;
}
} // namespace supramatic::setup
