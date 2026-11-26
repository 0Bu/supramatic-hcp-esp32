#pragma once
// Failure adapter only. Target verification uses the pinned portable libsodium SHA-256.
#include "mbedtls/sha256.h"
using crypto_hash_sha256_state = mbedtls_sha256_context;
inline int crypto_hash_sha256_init(crypto_hash_sha256_state* state) {
    mbedtls_sha256_init(state);
    return mbedtls_sha256_starts(state, 0);
}
inline int crypto_hash_sha256_update(crypto_hash_sha256_state* state, const uint8_t* data,
                                     size_t size) {
    return mbedtls_sha256_update(state, data, size);
}
inline int crypto_hash_sha256_final(crypto_hash_sha256_state* state, uint8_t* output) {
    return mbedtls_sha256_finish(state, output);
}
