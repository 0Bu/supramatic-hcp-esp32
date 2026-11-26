#pragma once
#include <cstddef>
#include <cstdint>
struct mbedtls_sha256_context {
    uint32_t state{};
};
inline void mbedtls_sha256_init(mbedtls_sha256_context* p) { p->state = 0; }
inline void mbedtls_sha256_free(mbedtls_sha256_context* p) { p->state = 0; }
inline int  mbedtls_sha256_starts(mbedtls_sha256_context*, int) { return 0; }
inline int  mbedtls_sha256_update(mbedtls_sha256_context* p, const uint8_t* data, size_t size) {
    for (size_t i = 0; i < size; ++i) p->state = p->state * 33 + data[i];
    return 0;
}
inline int mbedtls_sha256_finish(mbedtls_sha256_context* p, uint8_t* out) {
    for (size_t i = 0; i < 32; ++i) out[i] = static_cast<uint8_t>(p->state + i);
    return 0;
}
