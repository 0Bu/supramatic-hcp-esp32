// SPDX-License-Identifier: MIT
#pragma once
#include "ota.hpp"

namespace supramatic::ota::release_source {
struct Offer {
    StableImage             image;
    std::array<uint8_t, 32> manifest_sha;
};

// Only an explicit check may synchronize an unset clock.
const char* fetch_offer(Offer& offer, bool& newer);
// Revalidates the confirmed offer. On success, the caller owns the input.
const char* open_image(const Offer& offer, StableInput& input);
// Opens the latest verified archived stable image over HTTPS for a read-only stream headroom probe.
const char* open_archive_probe(Offer& offer, StableInput& input);
} // namespace supramatic::ota::release_source
