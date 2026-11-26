// tests/hex.hpp: hex text to bytes and back, for the suites.
#ifndef LOGOS_SDK_TESTS_HEX_HPP
#define LOGOS_SDK_TESTS_HEX_HPP

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace test {

inline int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// The bytes of an even-length hex string; an odd or non-hex string gives an empty result and `ok`
// false.
inline std::vector<std::uint8_t> unhex(std::string_view s, bool* ok = nullptr) {
    std::vector<std::uint8_t> out;
    if (ok) *ok = s.size() % 2 == 0;
    if (s.size() % 2 != 0) return out;
    out.reserve(s.size() / 2);
    for (std::size_t i = 0; i < s.size(); i += 2) {
        const int hi = nibble(s[i]), lo = nibble(s[i + 1]);
        if (hi < 0 || lo < 0) {
            if (ok) *ok = false;
            return {};
        }
        out.push_back(static_cast<std::uint8_t>(hi * 16 + lo));
    }
    return out;
}

inline std::string hex(std::span<const std::uint8_t> b) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    s.reserve(b.size() * 2);
    for (std::uint8_t x : b) {
        s.push_back(digits[x >> 4]);
        s.push_back(digits[x & 15]);
    }
    return s;
}

}  // namespace test

#endif  // LOGOS_SDK_TESTS_HEX_HPP
