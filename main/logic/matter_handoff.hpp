// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "setup_config.hpp"
#include <cstddef>
#include <cstdint>

namespace supramatic::matter_setup {
// The enum values are persisted, so Leaving/HomeKitOnly stay reserved even though the
// product no longer tears Matter down: start() migrates a stored HomeKitOnly to Commissioning.
enum class Mode : uint8_t {
    Commissioning,
    Leaving,
    HomeKitOnly,
    // Persisted by the retired captive-portal firmware. This build never enters it; a stored
    // value is migrated back to Commissioning so those devices re-enter Matter setup.
    Portal
};
#pragma pack(push, 1)
struct Config {
    uint32_t magic   = 0x534D4D31;
    uint16_t version = 1;
    Mode     mode    = Mode::Commissioning;
    uint8_t  reserved{};
    uint32_t passcode{};
    uint16_t discriminator{};
    uint8_t  salt[32]{};
    uint32_t crc{};
};
#pragma pack(pop)
inline bool passcode_valid(uint32_t code) {
    if (code == 0 || code > 99'999'998 || code == 12'345'678 || code == 87'654'321) return false;
    for (uint32_t digit = 1; digit <= 8; ++digit)
        if (code == digit * 11'111'111) return false;
    return true;
}
inline void seal(Config& config) {
    config.crc =
        setup::config_crc(reinterpret_cast<const uint8_t*>(&config), offsetof(Config, crc));
}
inline bool valid(const Config& config) {
    uint8_t salt_bits{};
    for (auto byte : config.salt) salt_bits |= byte;
    return config.magic == 0x534D4D31 && config.version == 1 && config.reserved == 0 &&
           config.mode <= Mode::Portal && passcode_valid(config.passcode) &&
           config.discriminator <= 4095 && salt_bits != 0 &&
           config.crc ==
               setup::config_crc(reinterpret_cast<const uint8_t*>(&config), offsetof(Config, crc));
}
inline bool should_start(Mode mode) { return mode == Mode::Commissioning || mode == Mode::Leaving; }
} // namespace supramatic::matter_setup
