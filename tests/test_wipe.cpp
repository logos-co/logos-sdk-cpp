// The wipe (G276; INTERFACE §1.4.1): strings and vectors zeroed to their capacity, the short-string
// buffer included; `Sensitive<T>` wipes when destroyed or moved from and offers no way to print it.
#include <logos/sdk/wipe.hpp>

#include "check.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace sdk = logos::sdk;

// Reads past the size, which AddressSanitizer refuses with libc++.
#if defined(__GNUC__) || defined(__clang__)
#define PAST_THE_SIZE __attribute__((no_sanitize("address")))
#else
#define PAST_THE_SIZE
#endif

namespace {

// There it refuses a write past the size too.
constexpr bool kNoWritePastTheSize =
#if defined(_LIBCPP_VERSION) && defined(__has_feature)
#if __has_feature(address_sanitizer)
    true;
#else
    false;
#endif
#else
    false;
#endif

// After a wipe the value is empty but keeps its buffer: every byte up to the capacity must be zero.
PAST_THE_SIZE bool zero_to_capacity(const std::string& s) {
    const char* p = s.data();
    for (std::size_t i = 0; i < s.capacity(); ++i)
        if (p[i] != 0) return false;
    return true;
}

template <class T, class A>
PAST_THE_SIZE bool zero_to_capacity(const std::vector<T, A>& v) {
    const auto* p = reinterpret_cast<const unsigned char*>(v.data());
    for (std::size_t i = 0; i < v.capacity() * sizeof(T); ++i)
        if (p[i] != 0) return false;
    return true;
}

// Counts what is allocated.
template <class T>
struct Counting {
    using value_type = T;
    static inline int allocations = 0;
    Counting() = default;
    template <class U>
    Counting(const Counting<U>&) noexcept {}
    T* allocate(std::size_t n) {
        ++allocations;
        return std::allocator<T>{}.allocate(n);
    }
    void deallocate(T* p, std::size_t n) noexcept { std::allocator<T>{}.deallocate(p, n); }
    friend bool operator==(const Counting&, const Counting&) { return true; }
};

// Elements that are all trivially copyable, and differ in how one is made.
constexpr std::uint64_t kHeld = 0xeeeeeeeeeeeeeeee;
struct Preset {
    std::uint64_t held = kHeld;
};
struct MoveOnly {
    std::uint64_t held = kHeld;
    MoveOnly() = default;
    MoveOnly(MoveOnly&&) = default;
    MoveOnly& operator=(MoveOnly&&) = default;
};
struct MayThrow {
    static inline int made = 0;
    std::uint64_t held = kHeld;
    MayThrow() noexcept(false) { ++made; }
};
struct NoDefault {
    std::uint64_t held;
    explicit NoDefault(std::uint64_t h) : held(h) {}
};
static_assert(std::is_trivially_copyable_v<Preset> && std::is_trivially_copyable_v<MoveOnly>);
static_assert(std::is_trivially_copyable_v<MayThrow> && std::is_trivially_copyable_v<NoDefault>);
static_assert(!std::is_copy_constructible_v<MoveOnly> && !std::is_nothrow_default_constructible_v<MayThrow>);

// Wipes a vector of 16 elements that was cut to `size`: all of it is zeroed, where it is, and nothing is allocated.
template <class T>
void check_wiped_in_place(std::size_t size, T (*make)()) {
    std::vector<T, Counting<T>> v;
    v.reserve(16);
    while (v.size() < 16) v.push_back(make());
    while (v.size() > size) v.pop_back();  // what it held stays past the size
    const T* const at = v.data();
    const std::size_t capacity = v.capacity();
    const int allocations = Counting<T>::allocations;
    sdk::wipe(v);
    CHECK(v.empty());
    CHECK(v.data() == at);
    CHECK_EQ(v.capacity(), capacity);
    CHECK_EQ(Counting<T>::allocations, allocations);
    CHECK(zero_to_capacity(v));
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

// The size goes up to the capacity for it, which must not move the elements: the old ones would be freed as they are.
TEST(a_vector_is_wiped_where_it_is) {
    for (const std::size_t size : {std::size_t{0}, std::size_t{3}, std::size_t{16}}) {
        check_wiped_in_place<std::uint8_t>(size, [] { return std::uint8_t{0xee}; });
        check_wiped_in_place<Preset>(size, [] { return Preset{}; });
        check_wiped_in_place<MoveOnly>(size, [] { return MoveOnly{}; });
    }
}

// Nor may that end the program in a constructor that throws, or need one that there is not. Such a vector is zeroed
// past its size as it is. Where that is refused (`kNoWritePastTheSize`) the vectors are full, and nothing would be
// constructed either way: there the count of `MayThrow` says nothing, and every other build has to hold it.
TEST(a_vector_is_wiped_without_its_elements_constructor) {
    for (const std::size_t size : {std::size_t{0}, std::size_t{3}, std::size_t{16}}) {
        const std::size_t cut = kNoWritePastTheSize ? 16 : size;
        check_wiped_in_place<NoDefault>(cut, [] { return NoDefault(kHeld); });
        MayThrow::made = 0;
        check_wiped_in_place<MayThrow>(cut, [] { return MayThrow{}; });
        CHECK_EQ(MayThrow::made, 16);  // the test's own
    }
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
