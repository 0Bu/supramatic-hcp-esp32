#pragma once
#include_next "mbedtls/sha256.h"
// Failure adapter only; SDK builds and artifact verification use real SHA-256.
inline int mbedtls_sha256(const uint8_t* p, size_t n, uint8_t* out, int mode) {
    mbedtls_sha256_context ctx{};
    mbedtls_sha256_starts(&ctx, mode);
    mbedtls_sha256_update(&ctx, p, n);
    return mbedtls_sha256_finish(&ctx, out);
}
