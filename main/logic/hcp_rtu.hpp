#pragma once
// Modbus RTU wire helpers. No SDK, heap, clock or transport dependencies.
#include <cstddef>
#include <cstdint>

namespace supramatic::hcp {

inline constexpr std::size_t RTU_MAX_ADU              = 256;
inline constexpr uint8_t     ACCESSORY_ADDRESS        = 2;
inline constexpr uint8_t     BROADCAST_ADDRESS        = 0;
inline constexpr uint8_t     WRITE_MULTIPLE_REGISTERS = 0x10;
inline constexpr uint8_t     READ_WRITE_REGISTERS     = 0x17;

inline uint16_t get_u16(const uint8_t* bytes) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(bytes[0]) << 8U) | bytes[1]);
}

inline void put_u16(uint8_t* bytes, uint16_t value) noexcept {
    bytes[0] = static_cast<uint8_t>(value >> 8U);
    bytes[1] = static_cast<uint8_t>(value);
}

// CRC-16/MODBUS: reflected polynomial 0xA001, initial value 0xFFFF.
// The RTU trailer puts the low byte first, independently of register byte order.
inline uint16_t crc16(const uint8_t* bytes, std::size_t size, uint16_t crc = 0xFFFF) noexcept {
    if (bytes == nullptr) return crc;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = static_cast<uint16_t>((crc >> 1U) ^ ((crc & 1U) != 0U ? 0xA001U : 0U));
    }
    return crc;
}

inline bool crc_valid(const uint8_t* frame, std::size_t size) noexcept {
    if (frame == nullptr || size < 4 || size > RTU_MAX_ADU) return false;
    const uint16_t expected =
        static_cast<uint16_t>(frame[size - 2] | (static_cast<uint16_t>(frame[size - 1]) << 8U));
    return crc16(frame, size - 2) == expected;
}

// On failure, leave the output byte-for-byte unchanged.
inline std::size_t append_crc(uint8_t* bytes, std::size_t payload_size,
                              std::size_t capacity) noexcept {
    if (bytes == nullptr || payload_size > RTU_MAX_ADU - 2 || capacity < payload_size + 2) return 0;
    const uint16_t crc      = crc16(bytes, payload_size);
    bytes[payload_size]     = static_cast<uint8_t>(crc);
    bytes[payload_size + 1] = static_cast<uint8_t>(crc >> 8U);
    return payload_size + 2;
}

inline bool register_range_valid(uint16_t first, uint16_t quantity) noexcept {
    return quantity != 0 && static_cast<uint32_t>(first) + quantity <= 0x10000UL;
}

} // namespace supramatic::hcp
