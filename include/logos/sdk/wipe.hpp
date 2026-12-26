// logos/sdk/wipe.hpp: erasure of what may hold a marked payload (INTERFACE §1.4.1).
//
// The kit's rules (`base/wipe.nim`, `base/wipe.c`; G276), carried over:
// - `secure_zero` zeroes memory with a call the compiler may not remove: `explicit_bzero` on glibc,
//   `SecureZeroMemory` on Windows, elsewhere `memset` followed by a compiler barrier that makes the
//   bytes observable [IMPL]. A plain `memset` before a free may be elided. A build with
//   AddressSanitizer takes the `memset` on glibc too: it checks what that writes, and not what
//   `explicit_bzero` does.
// - `wipe` on a `std::string` or `std::vector` zeroes it to its capacity, then empties it: bytes past
//   the size may hold what a longer value left there.
// - Wipes are explicit calls. `Sensitive<T>` is the one type that wipes in its destructor.
#ifndef LOGOS_SDK_WIPE_HPP
#define LOGOS_SDK_WIPE_HPP

#include "config.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

#if defined(__has_feature)
#if __has_feature(memory_sanitizer)
#include <sanitizer/msan_interface.h>
#define LOGOS_SDK_ZEROED(p, n) __msan_unpoison((p), (n))
#endif
#endif
#ifndef LOGOS_SDK_ZEROED
#define LOGOS_SDK_ZEROED(p, n) ((void)0)
#endif

#if defined(__SANITIZE_ADDRESS__)
#define LOGOS_SDK_ZERO_IS_CHECKED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define LOGOS_SDK_ZERO_IS_CHECKED 1
#endif
#endif

LOGOS_SDK_BEGIN

// Zeroes `n` bytes at `p`; nothing when `p` is null or `n` is zero.
inline void secure_zero(void* p, std::size_t n) noexcept {
    if (p == nullptr || n == 0) return;
#if defined(_WIN32)
    SecureZeroMemory(p, n);
#elif defined(__GLIBC__) && !defined(__ANDROID__) && !defined(LOGOS_SDK_ZERO_IS_CHECKED)
    explicit_bzero(p, n);
    // MemorySanitizer intercepts memset and bzero but not explicit_bzero (the kit's note, clang 21).
    LOGOS_SDK_ZEROED(p, n);
#elif defined(__GNUC__) || defined(__clang__)
    std::memset(p, 0, n);
    __asm__ __volatile__("" : : "r"(p) : "memory");
#else
    volatile unsigned char* q = static_cast<volatile unsigned char*>(p);
    while (n--) *q++ = 0;
#endif
}

// `wipe` overloads. A type of the module's own gets one by an overload found by argument-dependent
// lookup; `Sensitive<T>` calls `wipe(value)` unqualified.
template <class T>
    requires std::is_trivially_copyable_v<T>
inline void wipe(T& v) noexcept {
    secure_zero(static_cast<void*>(std::addressof(v)), sizeof(T));
}

inline void wipe(std::string& s) noexcept {
    // Zeroed to its capacity, the short-string buffer included, then emptied.
    s.resize(s.capacity());
    secure_zero(s.data(), s.size());
    s.clear();
}

template <class T, class A>
    requires std::is_trivially_copyable_v<T>
inline void wipe(std::vector<T, A>& v) noexcept {
    // Zeroed to its capacity, as a string is. With libc++ AddressSanitizer refuses a write past the size, so the size
    // goes up to the capacity first, where T has a constructor for that which cannot throw. The vector allocates
    // nothing for it, and what is constructed is zeroed with the rest. Two things are the module's own to know: an
    // allocator with a `construct` of its own makes these elements, and if that throws, the program ends here; and what
    // a constructor of T allocates for them is never freed.
    if constexpr (std::is_nothrow_default_constructible_v<T> && std::is_move_constructible_v<T>)
        v.resize(v.capacity());
    const std::size_t c = v.capacity();
    if (c > 0) secure_zero(static_cast<void*>(v.data()), c * sizeof(T));
    v.clear();
}

template <class T, class A>
    requires(!std::is_trivially_copyable_v<T>)
inline void wipe(std::vector<T, A>& v) noexcept {
    for (T& e : v) wipe(e);
    v.clear();
}

template <class T>
inline void wipe(std::optional<T>& o) noexcept {
    if (o.has_value()) wipe(*o);
    o.reset();
}

template <class T, std::size_t N>
    requires(!std::is_trivially_copyable_v<T>)
inline void wipe(std::array<T, N>& a) noexcept {
    for (T& e : a) wipe(e);
}

// [SPEC INTERFACE §1.4.1; IMPL] A marked value: wiped when it is destroyed or moved from, and given
// no stream operator, no formatter and no conversion, so a log line or a failure message cannot show
// it by accident (Fable P7). The value is reached through `reveal()`.
template <class T>
class Sensitive {
public:
    Sensitive() = default;
    explicit Sensitive(T value) : value_(std::move(value)) {}

    Sensitive(const Sensitive&) = default;
    Sensitive& operator=(const Sensitive& o) {
        if (this != &o) {
            wipe(value_);
            value_ = o.value_;
        }
        return *this;
    }

    // A moved-from value may keep its bytes (a short string's buffer is copied, not taken), so the
    // source is wiped.
    Sensitive(Sensitive&& o) noexcept(std::is_nothrow_move_constructible_v<T>) : value_(std::move(o.value_)) {
        wipe(o.value_);
    }
    Sensitive& operator=(Sensitive&& o) noexcept(std::is_nothrow_move_assignable_v<T>) {
        if (this != &o) {
            wipe(value_);
            value_ = std::move(o.value_);
            wipe(o.value_);
        }
        return *this;
    }

    ~Sensitive() { wipe(value_); }

    T& reveal() & noexcept { return value_; }
    const T& reveal() const& noexcept { return value_; }

    friend bool operator==(const Sensitive& a, const Sensitive& b) { return a.value_ == b.value_; }

private:
    T value_{};
};

template <class T>
inline void wipe(Sensitive<T>& s) noexcept {
    wipe(s.reveal());
}

LOGOS_SDK_END

#endif  // LOGOS_SDK_WIPE_HPP
