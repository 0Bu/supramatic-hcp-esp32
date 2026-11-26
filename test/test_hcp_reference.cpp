// SPDX-License-Identifier: AGPL-3.0-only
#include "../spikes/hcp-reference-capture/main/neutral.hpp"
#include <array>
#include <cassert>
#include <cstring>
using namespace hcp_reference;

template <size_t N, size_t M>
void golden(const std::array<uint8_t, N>& request, const std::array<uint8_t, M>& expected,
            Kind kind) {
    const auto r = respond(request.data(), request.size());
    assert(r.kind == kind && r.size == M);
    assert(!std::memcmp(r.bytes, expected.data(), M));
    for (size_t i = 0; i < N; ++i) {
        auto bad = request;
        bad[i] ^= 1;
        assert(respond(bad.data(), bad.size()).size == 0);
    }
    for (size_t n = 0; n < N; ++n) assert(respond(request.data(), n).size == 0);
}
int main() {
    // Original hkiam capture/source, including the independently supplied CRC.
    constexpr std::array<uint8_t, 19> scan{0x02, 0x17, 0x9c, 0xb9, 0x00, 0x05, 0x9c,
                                           0x41, 0x00, 0x03, 0x06, 0x00, 0x02, 0x00,
                                           0x00, 0x01, 0x02, 0xf8, 0x35};
    golden(scan,
           std::array<uint8_t, 15>{0x02, 0x17, 0x0a, 0x00, 0x00, 0x02, 0x05, 0x04, 0x30, 0x10, 0xff,
                                   0xa8, 0x45, 0x0e, 0xdf},
           Kind::Scan);
    golden(std::array<uint8_t, 17>{0x02, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0, 2, 4, 2, 3, 0, 0,
                                   0xe7, 0x9c},
           std::array<uint8_t, 21>{2, 0x17, 0x10, 2, 0, 3, 1, 0, 0,    0,   0,
                                   0, 0,    0,    0, 0, 0, 0, 0, 0x65, 0x0a},
           Kind::Status);
    golden(std::array<uint8_t, 17>{2, 0x17, 0x9c, 0xb9, 0, 2, 0x9c, 0x41, 0, 2, 4, 2, 4, 0x17, 0,
                                   0x79, 0x8d},
           std::array<uint8_t, 9>{2, 0x17, 4, 2, 0, 4, 0xfd, 8, 0xde}, Kind::Transfer);
    const uint8_t startup[]{2, '0', '1', '2', '3', 'A', 'B', 'C', 'D', 3, 10, 1, 1, 1, 1};
    assert(respond(startup, sizeof(startup)).size == 0);
    assert(respond(nullptr, 0).size == 0);
    std::array<uint8_t, 257> huge{};
    assert(respond(huge.data(), huge.size()).size == 0);
    Assembly a;
    a.append(scan.data(), 10);
    a.append(scan.data() + 10, scan.size() - 10);
    assert(a.finish().kind == Kind::Scan);
    a.append(huge.data(), huge.size());
    assert(a.lost && !a.finish().size);
    a.reset();
    a.append(scan.data(), scan.size());
    assert(a.finish().kind == Kind::Scan);
    // A dropped fragment or unknown valid transfer never admits a reply.
    a.lost = true;
    assert(!a.finish().size);
    auto unknown   = scan;
    unknown[12]    = 0x52;
    const auto sum = crc(unknown.data(), unknown.size() - 2);
    unknown[17]    = sum & 0xff;
    unknown[18]    = sum >> 8;
    assert(respond(unknown.data(), unknown.size()).kind == Kind::Unknown);
    assert(!respond(unknown.data(), unknown.size()).size);
    // Any admitted status reply has no actuator bits, irrespective of counter.
    for (unsigned c = 0; c < 256; ++c) {
        std::array<uint8_t, 17> p{
            2, 0x17, 0x9c, 0xb9, 0, 8, 0x9c, 0x41, 0, 2, 4, static_cast<uint8_t>(c), 3, 0, 0, 0, 0};
        const auto check = crc(p.data(), p.size() - 2);
        p[15]            = check & 0xff;
        p[16]            = check >> 8;
        const auto r     = respond(p.data(), p.size());
        assert(r.size == 21 && r.kind == Kind::Status && crc(r.bytes, r.size) == 0);
        for (unsigned i = 7; i < 19; ++i) assert(r.bytes[i] == 0);
    }
}
