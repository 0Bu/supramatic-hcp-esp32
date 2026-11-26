// SPDX-License-Identifier: AGPL-3.0-only
#include "../spikes/ulp-hcp/main/shared/scratch_test.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <vector>

struct SimulatedFlash {
    uint8_t               contract[32] = {1};
    poc_owner_state       guard{};
    std::vector<uint32_t> flash;
    unsigned              fault, writes = 0, erases = 0, checks = 0, publications = 0;
    explicit SimulatedFlash(unsigned f) : flash(0x800000 / 4, 0xa5a5a5a5), fault(f) {
        std::fill(flash.begin() + POC_SCRATCH_START / 4, flash.end(), UINT32_MAX);
        guard.magic      = POC_OWNER_MAGIC;
        guard.schema     = POC_OWNER_SCHEMA;
        guard.generation = 1;
        guard.cookie     = 91;
        memcpy(guard.contract, contract, 32);
        guard.check = poc_owner_checksum(guard);
    }
    bool publish(const poc_scratch& proof) {
        assert(poc_owner_valid(guard, contract));
        guard.scratch = proof;
        guard.check   = poc_owner_checksum(guard);
        ++publications;
        return true;
    }
    bool layout_erased() { return fault != 1; }
    bool alive(poc_scratch& proof) {
        // This exercises the real seal lifetime: mutating working progress must
        // never make the next retained-owner validation fail.
        assert(poc_owner_valid(guard, contract));
        ++proof.after.status_replies;
        return !(fault == 6 && ++checks == 300);
    }
    unsigned write_chunk(uint32_t nonce, unsigned pass, uint32_t offset) {
        assert(offset % 4096 == 0 && offset <= POC_SCRATCH_SIZE - POC_SCRATCH_CHUNK);
        ++writes;
        if (fault == 2) return 0;
        for (unsigned i = 0; i < POC_SCRATCH_CHUNK / 4; ++i) {
            auto& word = flash[(POC_SCRATCH_START + offset) / 4 + i];
            assert(word == UINT32_MAX);
            word = nonce ^ (pass * 0x9e3779b9U) ^ (offset + i * 4U);
        }
        return fault == 3 ? 1 : 2;
    }
    unsigned erase_chunk(uint32_t offset) {
        assert(offset % 4096 == 0 && offset <= POC_SCRATCH_SIZE - POC_SCRATCH_CHUNK);
        ++erases;
        if (fault == 4) return 0;
        auto begin = flash.begin() + (POC_SCRATCH_START + offset) / 4;
        std::fill(begin, begin + POC_SCRATCH_CHUNK / 4, UINT32_MAX);
        return fault == 5 ? 1 : 2;
    }
    void yield() {}
    bool is_erased() {
        return std::all_of(flash.begin() + POC_SCRATCH_START / 4, flash.end(),
                           [](auto word) { return word == UINT32_MAX; });
    }
    bool observe(poc_scratch& proof) {
        proof.after.status_replies += 100;
        return fault != 7;
    }
};
int main() {
    for (unsigned fault = 0; fault <= 7; ++fault) {
        SimulatedFlash driver(fault);
        poc_scratch    working{};
        working.nonce   = 17;
        working.state   = 1;
        const bool pass = poc_scratch_transfer(working, driver);
        assert(pass == (fault == 0));
        assert(poc_owner_valid(driver.guard, driver.contract));
        assert(std::all_of(driver.flash.begin(), driver.flash.begin() + POC_SCRATCH_START / 4,
                           [](auto word) { return word == 0xa5a5a5a5; }));
        if (!fault) {
            assert(working.written == 0x400000 && working.verified == 0x400000 &&
                   working.erased == 0x400000 && working.restored == 1);
            assert(driver.writes == 1024 && driver.erases == 1024 && driver.publications == 65);
        }
        if (fault == 1) assert(driver.writes == 0 && driver.erases == 0);
        if (fault == 2 || fault == 3) assert(driver.writes == 1 && driver.erases == 0);
        if (fault == 3) assert(working.written == 4096 && working.verified == 0);
        if (fault == 4 || fault == 5) assert(driver.erases == 1 && driver.writes == 128);
    }
    std::puts(
        "ULP scratch: full transfer, sealed-owner lifetime, bounds and injected failures passed");
}
