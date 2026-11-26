// SPDX-License-Identifier: AGPL-3.0-only
#include "logic/hcp_uap1.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace supramatic;
namespace {
std::vector<uint8_t> frame(std::initializer_list<uint8_t> bytes) {
    std::vector<uint8_t> out(bytes);
    out.resize(out.size() + 2);
    hcp::append_crc(out.data(), out.size() - 2, out.size());
    return out;
}
auto status() { return frame({2, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0, 2, 4, 0xab, 3, 0, 0}); }
auto ack() {
    return frame({2, 0x17, 0x9c, 0xb9, 0, 2, 0x9c, 0x41, 0, 3, 6, 0xac, 4, 0x19, 0, 2, 0});
}
size_t process(hcp::Responder& bus, const std::vector<uint8_t>& f, uint8_t* out, uint64_t at) {
    return bus.process(f.data(), f.size(), out, hcp::MAX_REPLY_BYTES, at);
}
} // namespace
int main() {
    uint8_t        out[hcp::MAX_REPLY_BYTES]{};
    hcp::Responder bus;
    process(bus, ack(), out, 10);
    assert(!bus.pause().confirmed); // Unsolicited, even with a valid CRC and named address.
    bus.request_pause(100);
    process(bus, ack(), out, 101);
    assert(!bus.pause().confirmed); // No preceding announcement in this attempt.
    assert(process(bus, status(), out, 102) == 21);
    assert(out[3] == 0xab && out[4] == 0 && out[5] == 3 && out[6] == 0x29);
    assert(hcp::get_u16(out + 7) == 2 && hcp::get_u16(out + 9) == 0);
    assert(bus.pause().announced && bus.last_action() == 0);
    const auto lamp_transfer =
        frame({2, 0x17, 0x9c, 0xb9, 0, 2, 0x9c, 0x41, 0, 2, 4, 0xad, 4, 0x17, 0});
    const auto rejected_before = bus.pause().rejected_acknowledgements;
    process(bus, lamp_transfer, out, 103);
    assert(out[3] == 0x2d && out[4] == 0 && out[5] == 4 && out[6] == 0xfd);
    assert(!bus.pause().confirmed && !bus.pause().acknowledgements &&
           bus.pause().rejected_acknowledgements == rejected_before);
    assert(!bus.submit(DoorCommand::Open, 103));
    assert(!bus.submit(DoorCommand::LightOn, 103));
    const auto original = ack();
    for (unsigned fault = 0; fault < 9; ++fault) {
        auto bad = original;
        if (fault == 0) bad[0] = 3;
        if (fault == 1) bad[0] = 0;
        if (fault == 2) bad[3] ^= 1;
        if (fault == 3) bad[7] ^= 1;
        if (fault == 4) bad[12] = 3;
        if (fault == 5) bad[13] = 0x18;
        if (fault == 6) bad[15] = 3;
        if (fault == 7) bad[10] = 4;
        hcp::append_crc(bad.data(), bad.size() - 2, bad.size());
        if (fault == 8) bad.back() ^= 1;
        process(bus, bad, out, 104 + fault);
        assert(!bus.pause().confirmed);
    }
    assert(bus.process(original.data(), original.size(), out, 8, 120) == 0);
    assert(!bus.pause().confirmed); // Output admission precedes state mutation.
    auto in_place = original;
    assert(bus.process(in_place.data(), in_place.size(), in_place.data(), in_place.size(), 121) ==
           9);
    assert(in_place[3] == 0x2c && in_place[4] == 0 && in_place[5] == 4 && in_place[6] == 0xfd);
    assert(hcp::crc_valid(in_place.data(), 9));
    assert(bus.pause().confirmed && bus.pause().named_address == 2);
    bus.invalidate_feedback();
    assert(bus.pause().transport_fault && !bus.pause().confirmed);
    process(bus, original, out, 122);
    assert(!bus.pause().confirmed);
    bus.end_pause();
    bus.request_pause(200);
    process(bus, original, out, 201);
    assert(!bus.pause().confirmed); // Previous attempt cannot authorize this one.
    process(bus, status(), out, 202);
    process(bus, original, out, 200 + hcp::pause_ack_timeout_us);
    assert(bus.pause().timed_out && !bus.pause().confirmed);
    process(bus, status(), out, 201 + hcp::pause_ack_timeout_us);
    assert(out[6] == 1 && hcp::get_u16(out + 7) == 0); // Neutral replies continue on timeout.
    bus.end_pause();
    bus.request_pause(3'000'000);
    process(bus, status(), out, 3'000'001);
    process(bus, original, out, 3'000'002);
    assert(bus.pause().confirmed && bus.pause().acknowledgements == 1);
    bus.end_pause();
    process(bus, original, out, 3'000'003);
    assert(!bus.pause().active && bus.pause().acknowledgements == 1);
    std::puts("HCP pause: wire values, solicited named ACK, aliasing, malformed/foreign/late/stale "
              "receipts and transport faults passed");
}
