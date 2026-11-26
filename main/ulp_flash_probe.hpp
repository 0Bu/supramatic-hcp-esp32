// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include "logic/ulp_flash_probe.hpp"
extern "C" supramatic::ulp::flash::Receipt hcp_ulp_flash_receipt;
namespace supramatic::flash_probe {
void initialize(const uint8_t* inherited_root = nullptr);
void evidence(ulp::flash::Receipt& output);
bool available();
bool retire_passed(); // retires only completed/restored proof, never a failed scratch operation
bool busy();
bool faulted();
bool queue(uint32_t nonce, uint32_t crc_count = 0, bool recover = false);
// 0: pending/idle, 1: passed (release inhibit), 2: failed (retain inhibit).
unsigned poll();
int      status_json(char* output, size_t capacity);
} // namespace supramatic::flash_probe
