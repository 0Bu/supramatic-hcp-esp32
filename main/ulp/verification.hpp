// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>
namespace supramatic::ulp {
// Cold verification runs before ARM. A retained warm owner keeps the original
// single-word pacing to avoid increasing RTC-bus contention during wire traffic.
template <class Read, class Update, class Yield>
int hash_code_words(uint32_t words, bool cold, Read read, Update update, Yield yield,
                    uint32_t& completed) {
    uint32_t       block[32];
    const uint32_t batch = cold ? 32U : 1U;
    for (uint32_t at = 0; at < words;) {
        const uint32_t count = words - at < batch ? words - at : batch;
        for (uint32_t i = 0; i < count; ++i) block[i] = read(at + i);
        const int error = update(block, count * sizeof(uint32_t));
        if (!error) completed += count;
        yield();
        if (error) return error;
        at += count;
    }
    return 0;
}
} // namespace supramatic::ulp
