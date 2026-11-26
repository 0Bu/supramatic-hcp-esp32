// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>
namespace supramatic::ulp {
// Retain the final inter-start interval and frame-end idle without another
// packet buffer. Values saturate at 65535 cycles; counter subtraction wraps.
inline uint32_t trace_bound16(uint32_t value) { return value < 65535U ? value : 65535U; }
inline uint32_t trace_start_delta(uint32_t start, uint32_t previous_end, uint32_t symbol_cycles) {
    return start - previous_end + symbol_cycles;
}
// Use the same strict margin as restart/flash/OTA admission, including equality.
inline bool timing_violation(uint32_t late, uint32_t limit) { return late >= limit; }
// Short ADUs leave their unused RX-buffer tail available for 256-cycle
// inter-start intervals. At most 32 raw bytes plus 31 intervals occupy 63 bytes.
// Longer ADUs overwrite that temporary tail normally and never expose it as trace.
inline unsigned trace_short_count(unsigned bytes) {
    return bytes > 1 && bytes <= 32 ? bytes - 1 : 0;
}
inline void trace_short_store(uint8_t* rx, unsigned preceding_bytes, uint32_t delta) {
    if (!preceding_bytes || preceding_bytes > 31) return;
    rx[64 - preceding_bytes] = static_cast<uint8_t>((delta >> 16U) ? 255 : delta >> 8U);
}
// Timing remains in the original RX tail in the frozen 64-byte capture.
inline uint32_t trace_short_read(const uint8_t* packed, unsigned raw_bytes, unsigned count,
                                 unsigned index) {
    if (count != trace_short_count(raw_bytes) || index >= count) return 0;
    return static_cast<uint32_t>(packed[63 - index]) << 8U;
}
} // namespace supramatic::ulp
