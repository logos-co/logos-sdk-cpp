// The wipe (G276; INTERFACE §1.4.1): strings and vectors zeroed to their capacity, the short-string
// buffer included; `Sensitive<T>` wipes when destroyed or moved from and offers no way to print it.
#include <logos/sdk/wipe.hpp>

#include "check.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace sdk = logos::sdk;

namespace {

// After a wipe the value is empty but keeps its buffer: every byte up to the capacity must be zero.
bool zero_to_capacity(const std::string& s) {
    const char* p = s.data();
    for (std::size_t i = 0; i < s.capacity(); ++i)
        if (p[i] != 0) return false;
    return true;
}

template <class T>
bool zero_to_capacity(const std::vector<T>& v) {
    const auto* p = reinterpret_cast<const unsigned char*>(v.data());
    for (std::size_t i = 0; i < v.capacity() * sizeof(T); ++i)
        if (p[i] != 0) return false;
    return true;
}

template <class T>
concept Streamable = requires(std::ostream& os, const T& v) { os << v; };

}  // namespace

TEST(secure_zero_zeroes) {
    unsigned char b[33];
    for (auto& x : b) x = 0xab;
    sdk::secure_zero(b, sizeof b);
    bool zero = true;
    for (auto x : b) zero = zero && x == 0;
    CHECK(zero);
    sdk::secure_zero(nullptr, 10);  // nothing
    sdk::secure_zero(b, 0);
}

TEST(a_string_is_zeroed_to_its_capacity) {
    std::string longer(100, 's');
    longer.resize(10);  // the tail past the size still holds 's'
    sdk::wipe(longer);
    CHECK(longer.empty());
    CHECK(zero_to_capacity(longer));
    std::string shorter = "tiny";  // in the short-string buffer
    sdk::wipe(shorter);
    CHECK(shorter.empty());
    CHECK(zero_to_capacity(shorter));
}

TEST(a_vector_is_zeroed_to_its_capacity) {
    std::vector<std::uint8_t> v(64, 0xee);
    v.erase(v.begin() + 3, v.end());  // the tail past the size still holds 0xee
    sdk::wipe(v);
    CHECK(v.empty());
    CHECK(zero_to_capacity(v));
    std::vector<std::string> vs = {std::string(50, 'a'), "b"};
    sdk::wipe(vs);
    CHECK(vs.empty());
}

TEST(optionals_and_arrays) {
    std::optional<std::string> o = std::string(40, 'o');
    sdk::wipe(o);
    CHECK(!o.has_value());
    std::array<std::uint8_t, 8> a{1, 2, 3, 4, 5, 6, 7, 8};
    sdk::wipe(a);
    CHECK(a == (std::array<std::uint8_t, 8>{}));
    std::array<std::string, 2> as{std::string(30, 'x'), "y"};
    sdk::wipe(as);
    CHECK(as[0].empty() && as[1].empty());
    std::uint64_t n = 0x1234;
    sdk::wipe(n);
    CHECK(n == 0);
}

TEST(sensitive_wipes_its_moved_from_source) {
    sdk::Sensitive<std::string> a(std::string("a secret"));
    sdk::Sensitive<std::string> b(std::move(a));
    CHECK(a.reveal().empty());
    CHECK(zero_to_capacity(a.reveal()));
    CHECK_EQ(b.reveal(), std::string("a secret"));
    sdk::Sensitive<std::string> c;
    c = std::move(b);
    CHECK(b.reveal().empty());
    CHECK_EQ(c.reveal(), std::string("a secret"));
    sdk::Sensitive<std::array<std::uint8_t, 4>> k(std::array<std::uint8_t, 4>{9, 9, 9, 9});
    auto k2 = std::move(k);
    CHECK(k.reveal() == (std::array<std::uint8_t, 4>{}));
    CHECK(k2.reveal()[0] == 9);
    sdk::wipe(c);
    CHECK(c.reveal().empty());
    const sdk::Sensitive<std::string> d(std::string("same"));
    const sdk::Sensitive<std::string> e(std::string("same"));
    CHECK(d == e);
}

// Fable P7: no stream operator, no conversion.
static_assert(!Streamable<sdk::Sensitive<std::string>>);
static_assert(!Streamable<sdk::Sensitive<int>>);
static_assert(!std::is_convertible_v<sdk::Sensitive<std::string>, std::string>);
static_assert(!std::is_convertible_v<sdk::Sensitive<std::string>, std::string_view>);
static_assert(!std::is_convertible_v<sdk::Sensitive<int>, int>);
