// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstdint>
#include <cstring>
namespace supramatic::setup {
// HomeKit IP setup payload: category, transport flag and decimal setup code in base 36.
class HapQR {
    char payload[24]{};

public:
    const char* get(uint32_t code, const char* setup_id, unsigned category) {
        std::memcpy(payload, "X-HM://", 7);
        uint64_t       bits       = (static_cast<uint64_t>(category) << 31) | (1ULL << 28) | code;
        constexpr char alphabet[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
        for (int i = 15; i >= 7; --i) {
            payload[i] = alphabet[bits % 36];
            bits /= 36;
        }
        std::memcpy(payload + 16, setup_id, 4);
        return payload;
    }
};
} // namespace supramatic::setup
