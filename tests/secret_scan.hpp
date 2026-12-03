// tests/secret_scan.hpp: finds a marked payload's bytes in memory that is being freed (INTERFACE
// §1.4.1). `test_secret_scan.cpp` replaces the global `new` and `delete`; between `start` and `stop`
// each freed block is searched for `kSecret`, coroutine frames included. The same `new` can be made to
// fail.
#ifndef LOGOS_TESTS_SECRET_SCAN_HPP
#define LOGOS_TESTS_SECRET_SCAN_HPP

#include <cstddef>
#include <string>
#include <string_view>

namespace secret_scan {

// Short enough for the small-string buffer of both standard libraries.
inline constexpr std::string_view kSecret = "S3CRETs3cre";

// The secret where a string keeps it on the heap.
inline std::string long_secret() {
    std::string s;
    s.reserve(6 * kSecret.size());  // one buffer, so the test itself frees no copy
    for (int i = 0; i < 6; ++i) s += kSecret;
    return s;
}

void start() noexcept;
int stop() noexcept;  // the freed blocks that held the secret since `start`

// This thread's `n`th `new` from here throws `std::bad_alloc` (0: none does), in a build with exceptions.
// Returns how far off the one asked for before still was (0: it has thrown).
int fail_new(int n) noexcept;
// This thread's `n`th `new (std::nothrow)` from here gives null.
void fail_nothrow_new(int n) noexcept;
// This thread's next `new` of exactly `size` bytes calls `fn(arg)` first (null: none does).
void on_new(std::size_t size, void (*fn)(void*), void* arg) noexcept;

}  // namespace secret_scan

#endif  // LOGOS_TESTS_SECRET_SCAN_HPP
