// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "owner_state.h"

// Main-only transfer engine. The driver supplies guarded real flash operations
// or host fault injection. Working counters never mutate the sealed RTC record.
template <class Driver> bool poc_scratch_transfer(poc_scratch& proof, Driver& driver) {
    proof.state = 2;
    if (!driver.publish(proof) || !driver.layout_erased()) return false;
    for (unsigned pass = 0; pass < POC_SCRATCH_PASSES; ++pass) {
        for (uint32_t offset = 0; offset < POC_SCRATCH_SIZE; offset += POC_SCRATCH_CHUNK) {
            if (!driver.alive(proof)) return false;
            const unsigned result = driver.write_chunk(proof.nonce, pass, offset);
            if (result) proof.written += POC_SCRATCH_CHUNK;
            if (result != 2) return false;
            proof.verified += POC_SCRATCH_CHUNK;
            driver.yield();
            if (offset % 0x20000U == 0 && !driver.publish(proof)) return false;
        }
        for (uint32_t offset = 0; offset < POC_SCRATCH_SIZE; offset += POC_SCRATCH_CHUNK) {
            if (!driver.alive(proof)) return false;
            const unsigned result = driver.erase_chunk(offset);
            if (result) proof.erased += POC_SCRATCH_CHUNK;
            if (result != 2) return false;
            driver.yield();
            if (offset % 0x20000U == 0 && !driver.publish(proof)) return false;
        }
    }
    proof.restored = driver.is_erased();
    return proof.restored && driver.alive(proof) && driver.observe(proof) &&
           proof.written == POC_SCRATCH_SIZE * POC_SCRATCH_PASSES &&
           proof.verified == proof.written && proof.erased == proof.written;
}
