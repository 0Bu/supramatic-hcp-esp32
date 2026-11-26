#include "logic/hcp_uap1.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

namespace {
std::size_t allocations = 0;
}

void* operator new(std::size_t size) {
    ++allocations;
    if (void* pointer = std::malloc(size == 0 ? 1 : size)) return pointer;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void  operator delete(void* pointer) noexcept { std::free(pointer); }
void  operator delete[](void* pointer) noexcept { std::free(pointer); }
void  operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void  operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

namespace {
using namespace supramatic::hcp;

[[noreturn]] void fail(unsigned iteration, const char* invariant) {
    std::fprintf(stderr, "fuzz iteration %u: %s\n", iteration, invariant);
    std::abort();
}

uint32_t next(uint32_t& state) {
    state ^= state << 13U;
    state ^= state >> 17U;
    state ^= state << 5U;
    return state;
}

void run(uint32_t seed) {
    uint32_t                             random = seed;
    Responder                            responder;
    std::array<uint8_t, RTU_MAX_ADU + 4> input{};
    std::array<uint8_t, RTU_MAX_ADU + 4> output{};
    for (unsigned iteration = 0; iteration < 20000; ++iteration) {
        for (auto& byte : input) byte = static_cast<uint8_t>(next(random));
        std::size_t size = next(random) % (RTU_MAX_ADU + 3);
        switch (iteration % 4) {
        case 0:
            input[0] = ACCESSORY_ADDRESS;
            input[1] = READ_WRITE_REGISTERS;
            put_u16(input.data() + 2, STATE_REGISTER);
            put_u16(input.data() + 4, iteration % 3 == 0 ? 2 : iteration % 3 == 1 ? 5 : 8);
            put_u16(input.data() + 6, COMMAND_REGISTER);
            put_u16(input.data() + 8, 1);
            input[10] = 2;
            size      = 15;
            break;
        case 1:
            input[0] = BROADCAST_ADDRESS;
            input[1] = WRITE_MULTIPLE_REGISTERS;
            put_u16(input.data() + 2, BROADCAST_REGISTER);
            put_u16(input.data() + 4, 7);
            input[6] = 14;
            size     = 23;
            break;
        default:
            break;
        }
        // Some CRC-valid structured requests mutate a header field, not merely
        // corrupt its trailer. This explores quantity/address admission paths.
        if (iteration % 7 == 0) input[next(random) % 11] ^= static_cast<uint8_t>(next(random));
        if (size >= 4 && size <= RTU_MAX_ADU && iteration % 5 != 0)
            append_crc(input.data(), size - 2, input.size());

        output.fill(0xA5);
        const auto        input_before       = input;
        const std::size_t capacity           = next(random) % 25;
        const std::size_t allocations_before = allocations;
        const bool        broadcast_address  = input[0] == BROADCAST_ADDRESS;
        const auto        written =
            responder.process(input.data(), size, output.data() + 1, capacity, iteration * 1000ULL);
        if (allocations != allocations_before) fail(iteration, "responder allocated heap storage");
        if (input != input_before) fail(iteration, "input modified");
        if (written > capacity || written > MAX_REPLY_BYTES)
            fail(iteration, "output length exceeded bounds");
        if (output[0] != 0xA5) fail(iteration, "output underrun");
        for (std::size_t i = 1 + written; i < output.size(); ++i)
            if (output[i] != 0xA5) fail(iteration, "partial/extra output write");
        if (broadcast_address && written != 0) fail(iteration, "broadcast received response");
        if (written != 0) {
            const uint8_t* reply = output.data() + 1;
            if (!crc_valid(reply, written)) fail(iteration, "response CRC invalid");
            if (reply[0] != ACCESSORY_ADDRESS) fail(iteration, "response address invalid");
            if (reply[1] == READ_WRITE_REGISTERS) {
                if (written != 9 && written != 15 && written != 21)
                    fail(iteration, "unknown status length");
                if (reply[2] + 5U != written) fail(iteration, "response byte count invalid");
                if (written == 21)
                    for (std::size_t i = 7; i < 19; ++i)
                        if (reply[i] != 0) fail(iteration, "non-neutral command/payload register");
            } else if (written != 5 || (reply[1] & 0x80U) == 0) {
                fail(iteration, "unexpected response function/shape");
            }
        }
    }
}
} // namespace

int main() {
    // Fixed, reproducible corpora; not a claim of open-ended coverage or wire timing.
    for (const uint32_t seed : {0x1U, 0xA131U, 0xC001D00DU, 0x9D319CB9U}) run(seed);
    std::puts(
        "hcp corpus: 80000 deterministic cases; bounded output and zero responder allocations");
    return 0;
}
