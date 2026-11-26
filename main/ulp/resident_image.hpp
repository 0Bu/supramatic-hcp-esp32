// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "resident_view.hpp"
namespace supramatic::ulp {
struct ResidentImage {
    const Contract&       contract;
    const ResidentLayout& layout;
    const uint8_t*        binary;
    size_t                bytes;
};
const ResidentImage& resident_image(unsigned index);
const Contract&      active_contract();
unsigned             active_resident();
bool                 motion_kernel_ready();
// Called only by the sole HCP owner while its neutral UART keeper owns the bus.
void bind_resident(unsigned index, uint32_t cookie);
} // namespace supramatic::ulp
