// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include "../logic/ota_retention.hpp"
#include "restart.hpp"
namespace supramatic::ulp {
// Embedded in the signed image. Distinct from the legacy RTC-slow OTA ABI.
struct Contract {
    char     magic[8];
    uint32_t schema, reserve, immutable_bytes, shared_offset, shared_bytes, report_offset;
    uint8_t  binary_sha[32], immutable_sha[32], abi_sha[32];
};
static_assert(sizeof(Contract) == 128);
struct Owner {
    uint32_t magic, cookie;
    Contract contract;
    uint32_t check;
};
// One allocation fixes the retention layout across independently linked images.
// Each subrecord has its own checksum; progress never reseals another record.
struct CpuRetention {
    Owner                         owner;
    ota::retention::BenchTicket   ticket;
    ota::retention::AttemptReport attempt;
    ota::retention::BusTicket     bus;
    RestartReceipt                restart;
};
static_assert(sizeof(Owner) == 140 && sizeof(CpuRetention) == 372);
// RTC_NOINIT prevents linker clearing, but cannot suppress C++ constructors.
static_assert(std::is_trivial<CpuRetention>::value,
              "Retained records must not run a startup constructor");
static_assert(offsetof(CpuRetention, ticket) == 140 && offsetof(CpuRetention, attempt) == 180 &&
              offsetof(CpuRetention, bus) == 280 && offsetof(CpuRetention, restart) == 324);
} // namespace supramatic::ulp
extern "C" supramatic::ulp::CpuRetention hcp_ulp_retained;
