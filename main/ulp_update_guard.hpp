// SPDX-License-Identifier: MIT
#pragma once
#include "ulp/restart.hpp"
namespace supramatic::ulp_update {
void           initialize(bool native_pending);
bool           recover_confirmed_boot();
void           probation_timeout();
void           observe_crc();
bool           crc_ready(const GarageObservation& observation, uint64_t now);
bool           disconnected_ready(const GarageObservation& observation, uint64_t now);
bool           disconnected_ready();
const uint8_t* inherited_root();
bool           boot_authorized();
bool           disconnected_boot();
bool           disconnected_active();
enum class Eligibility : uint8_t { Blocked, Live, Disconnected };
Eligibility eligibility(const ulp::RestartReceipt& restart);
bool        eligible(const ulp::RestartReceipt& restart);
bool        recovery_ready(const GarageObservation& observation);
bool        begin(const uint8_t* target_elf, uint32_t nonce, const ulp::RestartReceipt& restart);
enum class ProbationContinuity : uint8_t { Lost, AwaitingFirstStatus, Held };
bool                held();
ProbationContinuity probation_continuity();
ProbationContinuity probation_continuity(const GarageObservation& observation, uint64_t now_us);
bool                selected();
bool                confirmed();
bool                prepare_confirmation();
bool                cancel_selection();
bool                cancelled_target(uint8_t (&target)[32]);
bool                retryable();
bool                requalify(const GarageObservation& observation);
bool                prepare_live_flash_probe(const GarageObservation& observation);
void                failed();
#ifdef SUPRAMATIC_ULP_RESIDENT_BRIDGE
void reset_after_migration();
#endif
const char* blocked_reason();
int         status_json(char* output, size_t capacity);
} // namespace supramatic::ulp_update
