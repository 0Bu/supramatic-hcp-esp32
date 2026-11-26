// SPDX-License-Identifier: AGPL-3.0-only
// Offline evidence utility, not a generated expectation or a hardware test.
#include "logic/hcp_uap1.hpp"
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
unsigned nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    throw std::runtime_error("invalid hexadecimal fixture");
}
std::vector<uint8_t> bytes(const std::string& text, size_t maximum) {
    if (text == "-") return {};
    if (text.empty() || text.size() % 2 || text.size() > 2 * maximum)
        throw std::runtime_error("invalid fixture size");
    std::vector<uint8_t> result;
    for (size_t i = 0; i < text.size(); i += 2)
        result.push_back(static_cast<uint8_t>((nibble(text[i]) << 4) | nibble(text[i + 1])));
    return result;
}
std::string hex(const uint8_t* p, size_t n) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string           text;
    for (size_t i = 0; i < n; ++i) {
        text += digits[p[i] >> 4];
        text += digits[p[i] & 15];
    }
    return text.empty() ? "-" : text;
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::runtime_error("usage: hcp_capture_replay fixture.txt");
        std::ifstream input(argv[1]);
        if (!input) throw std::runtime_error("fixture unavailable");
        supramatic::hcp::ContinuousResponder core;
        std::string                          line;
        uint64_t                             last_time = 0;
        size_t                               rows = 0, mismatches = 0, responses = 0;
        while (std::getline(input, line)) {
            if (line.empty() || line[0] == '#') continue;
            if (line.size() > 1024) throw std::runtime_error("fixture line exceeds bound");
            uint64_t           now;
            std::string        request_text, expected_text, trailing;
            std::istringstream fields(line);
            if (!(fields >> now >> request_text >> expected_text) || fields >> trailing ||
                now < last_time)
                throw std::runtime_error("invalid/non-monotonic fixture row");
            last_time          = now;
            const auto request = bytes(request_text, 256), expected = bytes(expected_text, 21);
            uint8_t    reply[21]{};
            const auto n = core.process(request.data(), request.size(), reply, sizeof(reply), now);
            ++rows;
            if (n) ++responses;
            if (n != expected.size() || !std::equal(expected.begin(), expected.end(), reply)) {
                if (mismatches++ < 10)
                    std::cerr << "row=" << rows << " request=" << request_text
                              << " recorded=" << expected_text << " product=" << hex(reply, n)
                              << '\n';
            }
            if (core.take_last_action()) throw std::runtime_error("unexpected actuator action");
        }
        if (!rows) throw std::runtime_error("empty fixture");
        std::cout << "{\"frames\":" << rows << ",\"responses\":" << responses
                  << ",\"reply_mismatches\":" << mismatches
                  << ",\"actuator_actions\":0,\"timing_acceptance\":false}\n";
        return mismatches ? 1 : 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 2;
    }
}
