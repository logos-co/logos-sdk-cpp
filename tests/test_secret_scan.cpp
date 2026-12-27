// tests/test_secret_scan.cpp: the global `new` and `delete` behind `secret_scan.hpp`.
#include "check.hpp"
#include "secret_scan.hpp"

#include <logos/sdk/config.hpp>

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#if defined(__APPLE__)
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif

namespace {

std::atomic<bool> g_on{false};
std::atomic<int> g_hits{0};

std::size_t block_size(void* p) noexcept {
#if defined(__APPLE__)
    return malloc_size(p);
#elif defined(_WIN32)
    return _msize(p);
#else
    return malloc_usable_size(p);
#endif
}

// Zeroed whole, so a block is not found to hold what the test itself left in it before `start`.
void* take(std::size_t n) noexcept {
    void* p = std::malloc(n == 0 ? 1 : n);
    // _FORTIFY_SOURCE knows `n` and would end the program: the block is larger.
    asm volatile("" : "+r"(p));
    if (p != nullptr) std::memset(p, 0, block_size(p));
    return p;
}

void give(void* p) noexcept {
    if (p == nullptr) return;
    if (g_on.load(std::memory_order_acquire)) {
        const std::string_view block(static_cast<const char*>(p), block_size(p));
        if (block.find(secret_scan::kSecret) != std::string_view::npos) g_hits.fetch_add(1);
    }
    std::free(p);
}

thread_local int g_fail_new = 0;
thread_local int g_fail_nothrow_new = 0;
thread_local std::size_t g_on_new_size = 0;
thread_local void (*g_on_new)(void*) = nullptr;
thread_local void* g_on_new_arg = nullptr;

void* take_or_die(std::size_t n) {
    if (g_on_new != nullptr && n == g_on_new_size) std::exchange(g_on_new, nullptr)(g_on_new_arg);
#if LOGOS_SDK_EXCEPTIONS
    if (g_fail_new > 0 && --g_fail_new == 0) throw std::bad_alloc();
#endif
    void* p = take(n);
    if (p == nullptr) std::abort();
    return p;
}

void* take_or_null(std::size_t n) noexcept {
    if (g_fail_nothrow_new > 0 && --g_fail_nothrow_new == 0) return nullptr;
    return take(n);
}

}  // namespace

void* operator new(std::size_t n) { return take_or_die(n); }
void* operator new[](std::size_t n) { return take_or_die(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return take_or_null(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return take_or_null(n); }
void operator delete(void* p) noexcept { give(p); }
void operator delete[](void* p) noexcept { give(p); }
void operator delete(void* p, std::size_t) noexcept { give(p); }
void operator delete[](void* p, std::size_t) noexcept { give(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { give(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { give(p); }

namespace secret_scan {

void start() noexcept {
    g_hits.store(0);
    g_on.store(true, std::memory_order_release);
}

int stop() noexcept {
    g_on.store(false, std::memory_order_release);
    return g_hits.load();
}

int fail_new(int n) noexcept { return std::exchange(g_fail_new, n); }
void fail_nothrow_new(int n) noexcept { g_fail_nothrow_new = n; }
void on_new(std::size_t size, void (*fn)(void*), void* arg) noexcept {
    g_on_new_size = size;
    g_on_new_arg = arg;
    g_on_new = fn;
}

}  // namespace secret_scan

namespace {

TEST(secret_scan_sees_what_is_freed) {
    secret_scan::start();
    { const std::string s = secret_scan::long_secret(); }
    CHECK(secret_scan::stop() > 0);
    secret_scan::start();
    {
        // Plain bytes, no short string: libc++ 22 may write over a string's own bytes when it is destroyed (seen with
        // UBSan's alignment check), and then no scan finds what was in it.
        struct Holds {
            char bytes[24];
        };
        auto small = std::make_unique<Holds>();
        secret_scan::kSecret.copy(small->bytes, sizeof small->bytes);
        // gcc drops a store to memory that is only freed next.
        asm volatile("" : : "r"(small.get()) : "memory");
    }
    CHECK_EQ(secret_scan::stop(), 1);
    secret_scan::start();
    { auto none = std::make_unique<std::string>("nothing to see"); }
    CHECK_EQ(secret_scan::stop(), 0);
}

}  // namespace
