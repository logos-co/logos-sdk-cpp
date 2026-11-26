// logos/sdk/arena.hpp: the storage behind one typed response (INTERFACE §2.4, §2.7, §2.7.1).
//
// The kit's `CallArena` (`codegen/callrt.nim`; I72), carried over:
// - Blocks come from the C allocator and are chained through their first word. Each block's 16-byte
//   header keeps the payload aligned for every member type; its second word is the payload's size, so
//   the release zeroes the whole block before freeing it (G276).
// - On success the arena becomes the response owner (§2.7.1): its state is the newest block, and its
//   release frees the chain. That needs the C allocator only, so a caller may clear owners on any
//   thread, and distinct owners concurrently.
// - A response that allocated nothing gets the empty owner.
// - On failure the arena is released before the call returns (its destructor, if nothing else).
// - An empty byte string or list points to static storage, never null [IMPL; I72]: every reading of
//   §2.3 accepts a non-null pointer with zero length. That storage is never written.
#ifndef LOGOS_SDK_ARENA_HPP
#define LOGOS_SDK_ARENA_HPP

#include "abi.hpp"
#include "config.hpp"
#include "expected.hpp"
#include "failure.hpp"
#include "wipe.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>

LOGOS_SDK_BEGIN

namespace detail {

inline constexpr std::size_t kBlockHeader = 16;

// Blocks allocated and not yet released, across all threads (tests).
inline std::atomic<long> live_arena_blocks{0};

// Test hook: the n-th arena allocation from now on this thread fails as if out of memory.
inline int& arena_fail_countdown() noexcept {
    static thread_local int n = 0;
    return n;
}

alignas(16) inline const unsigned char empty_storage[16] = {};

}  // namespace detail

namespace testing {

inline long arena_blocks() noexcept { return detail::live_arena_blocks.load(); }
inline void fail_arena_allocation(int n) noexcept { detail::arena_fail_countdown() = n; }

}  // namespace testing

class CallArena {
public:
    CallArena() noexcept = default;
    CallArena(const CallArena&) = delete;
    CallArena& operator=(const CallArena&) = delete;
    CallArena(CallArena&& x) noexcept : head_(std::exchange(x.head_, nullptr)) {}
    CallArena& operator=(CallArena&& x) noexcept {
        if (this != &x) {
            release();
            head_ = std::exchange(x.head_, nullptr);
        }
        return *this;
    }
    ~CallArena() { release(); }

    bool empty() const noexcept { return head_ == nullptr; }

    // `size` zeroed bytes owned by the arena, aligned to 16.
    Expected<void*, Failure> alloc(std::size_t size) noexcept {
        int& countdown = detail::arena_fail_countdown();
        if (countdown > 0 && --countdown == 0) return unexpected(Failure(ErrorCode::Module));
        if (size > SIZE_MAX - detail::kBlockHeader) return unexpected(Failure(ErrorCode::Module));
        void* p = std::calloc(1, detail::kBlockHeader + size);
        if (p == nullptr) return unexpected(Failure(ErrorCode::Module));
        std::memcpy(p, &head_, sizeof(void*));
        const std::uint64_t n = size;
        std::memcpy(static_cast<std::uint8_t*>(p) + 8, &n, sizeof n);
        head_ = p;
        detail::live_arena_blocks.fetch_add(1);
        return static_cast<void*>(static_cast<std::uint8_t*>(p) + detail::kBlockHeader);
    }

    // [SPEC INTERFACE §2.2] A NUL-terminated copy. A text holding U+0000 has no canonical C value.
    Expected<const char*, Failure> text(std::string_view s) noexcept {
        if (s.find('\0') != std::string_view::npos) return unexpected(Failure(ErrorCode::Module));
        auto p = alloc(s.size() + 1);
        if (!p) return unexpected(std::move(p).error());
        if (!s.empty()) std::memcpy(*p, s.data(), s.size());
        return static_cast<const char*>(*p);
    }

    // [SPEC INTERFACE §2.2, §2.3] An unbounded or ranged byte string's pointer and length.
    Expected<void, Failure> bytes(std::span<const std::uint8_t> b, const std::uint8_t*& data, std::size_t& len) noexcept {
        if (b.empty()) {
            data = static_cast<const std::uint8_t*>(empty_storage());
            len = 0;
            return {};
        }
        auto p = alloc(b.size());
        if (!p) return unexpected(std::move(p).error());
        std::memcpy(*p, b.data(), b.size());
        data = static_cast<const std::uint8_t*>(*p);
        len = b.size();
        return {};
    }

    // [SPEC INTERFACE §2.3] Zeroed storage for `n` list elements; the static storage when n is 0.
    template <class T>
    Expected<T*, Failure> list(std::size_t n) noexcept {
        static_assert(alignof(T) <= 16, "an arena block aligns its payload to 16");
        if (n == 0) return const_cast<T*>(static_cast<const T*>(empty_storage()));
        if (n > SIZE_MAX / sizeof(T)) return unexpected(Failure(ErrorCode::Module));
        auto p = alloc(n * sizeof(T));
        if (!p) return unexpected(std::move(p).error());
        return static_cast<T*>(*p);
    }

    // [SPEC INTERFACE §2.3] Zeroed storage for a recursive pointer's target.
    template <class T>
    Expected<T*, Failure> boxed() noexcept {
        static_assert(alignof(T) <= 16, "an arena block aligns its payload to 16");
        auto p = alloc(sizeof(T));
        if (!p) return unexpected(std::move(p).error());
        return static_cast<T*>(*p);
    }

    // [SPEC INTERFACE §2.4, §2.7.1] Transfers the arena to a response owner: the empty owner when it
    // holds nothing.
    logos_response_owner_t owner() noexcept {
        if (head_ == nullptr) return logos_response_owner_t{};
        return logos_response_owner_t{std::exchange(head_, nullptr), &CallArena::release_blocks};
    }

    // Frees everything the arena holds (a failed call).
    void release() noexcept {
        release_blocks(head_);
        head_ = nullptr;
    }

    // What empty byte strings and lists point to.
    static const void* empty_storage() noexcept { return detail::empty_storage; }

    // [SPEC INTERFACE §2.7.1] The owner's release: the C allocator only. Each block is zeroed first:
    // it may hold a marked response.
    static void release_blocks(void* state) noexcept {
        void* p = state;
        while (p != nullptr) {
            void* next;
            std::memcpy(&next, p, sizeof(void*));
            std::uint64_t size;
            std::memcpy(&size, static_cast<std::uint8_t*>(p) + 8, sizeof size);
            secure_zero(p, detail::kBlockHeader + static_cast<std::size_t>(size));
            std::free(p);
            detail::live_arena_blocks.fetch_sub(1);
            p = next;
        }
    }

private:
    void* head_ = nullptr;
};

LOGOS_SDK_END

#endif  // LOGOS_SDK_ARENA_HPP
