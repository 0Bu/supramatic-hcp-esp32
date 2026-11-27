// SPDX-License-Identifier: AGPL-3.0-only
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
} // namespace supramatic::ota::release_source
