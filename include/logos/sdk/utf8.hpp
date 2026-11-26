// logos/sdk/utf8.hpp: the strict UTF-8 check and the boundary cut.
//
// - `is_valid_utf8` is RFC 3629's: no overlong forms, no surrogates, nothing above U+10FFFF. It is
//   the kit's `cbor/utf8.nim`, byte for byte, so the two SDKs and the kit refuse the same text.
// - `utf8_cut` is the kit's `utf8Cut` (`base/utf8clip.nim`; I135): the longest prefix of at most n
//   bytes that does not end inside a sequence.
#ifndef LOGOS_SDK_UTF8_HPP
#define LOGOS_SDK_UTF8_HPP

#include "config.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

LOGOS_SDK_BEGIN

inline bool is_valid_utf8(std::span<const std::uint8_t> s) noexcept {
    std::size_t i = 0;
    const std::size_t len = s.size();
    while (i < len) {
        const std::uint8_t c = s[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        std::size_t need;
        std::uint8_t lo = 0x80, hi = 0xbf;
        if (c >= 0xc2 && c <= 0xdf) {
            need = 1;
        } else if (c == 0xe0) {
            need = 2;
            lo = 0xa0;
        } else if ((c >= 0xe1 && c <= 0xec) || c == 0xee || c == 0xef) {
            need = 2;
        } else if (c == 0xed) {
            need = 2;
            hi = 0x9f;
        } else if (c == 0xf0) {
            need = 3;
            lo = 0x90;
        } else if (c >= 0xf1 && c <= 0xf3) {
            need = 3;
        } else if (c == 0xf4) {
            need = 3;
            hi = 0x8f;
        } else {
            return false;
        }
        if (i + need > len - 1) return false;
        const std::uint8_t second = s[i + 1];
        if (second < lo || second > hi) return false;
        for (std::size_t k = 2; k <= need; ++k) {
            if ((s[i + k] & 0xc0) != 0x80) return false;
        }
        i += need + 1;
    }
    return true;
}

inline bool is_valid_utf8(std::string_view s) noexcept {
    return is_valid_utf8(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()));
}

// [IMPL; I135] The length of the longest prefix of `s` with at most `n` bytes that does not end
// inside a UTF-8 sequence: `s.size()` when that fits, else `n` moved back over the continuation
// bytes at the cut. A valid string cut there stays valid.
constexpr std::size_t utf8_cut(std::string_view s, std::size_t n) noexcept {
    if (s.size() <= n) return s.size();
    std::size_t r = n;
    while (r > 0 && (static_cast<std::uint8_t>(s[r]) & 0xc0) == 0x80) --r;
    return r;
}

constexpr std::string_view clip_utf8(std::string_view s, std::size_t n) noexcept {
    return s.substr(0, utf8_cut(s, n));
}

LOGOS_SDK_END

#endif  // LOGOS_SDK_UTF8_HPP
