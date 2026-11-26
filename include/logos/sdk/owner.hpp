// logos/sdk/owner.hpp: ownership across the boundary (INTERFACE §2.7, §2.7.1, §2.7.2) as RAII
// (stepSDK-plan.md §4.2).
//
// The consumer's side:
// - `ResponseOwner`: move-only; clears its `logos_response_owner_t` exactly once, after the last use,
//   through `logos_response_owner_clear` (§2.7.1).
// - `TypedResponse<Outputs>`: a typed call's caller-allocated outputs and their owner; clearing it
//   clears the owner and resets the outputs as if by `{0}` (§2.7.2), and doing so again is harmless.
// - `DispatchBuffer`: a serialized dispatch response, released through the same instance's
//   `_MODULE_free` (§2.7).
// The provider's side:
// - `store_response` / `free_response`: the dispatch response buffer `_MODULE_free` releases, from the
//   C allocator, so any thread may free it (§2.7, §2.8), zeroed before it is freed (G276). As the
//   kit's `storeResponse` and `kitFree`: a 16-byte header holds the length.
//
// Every destructor and release here is `noexcept` (IF l.1830: no exception crosses the ABI).
#ifndef LOGOS_SDK_OWNER_HPP
#define LOGOS_SDK_OWNER_HPP

#include "abi.hpp"
#include "config.hpp"
#include "expected.hpp"
#include "failure.hpp"
#include "wipe.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>
#include <utility>

LOGOS_SDK_BEGIN

class ResponseOwner {
public:
    ResponseOwner() noexcept = default;
    // Takes the ownership right `o` carries.
    explicit ResponseOwner(logos_response_owner_t o) noexcept : o_(o) {}

    ResponseOwner(const ResponseOwner&) = delete;
    ResponseOwner& operator=(const ResponseOwner&) = delete;
    ResponseOwner(ResponseOwner&& x) noexcept : o_(std::exchange(x.o_, logos_response_owner_t{})) {}
    ResponseOwner& operator=(ResponseOwner&& x) noexcept {
        if (this != &x) {
            clear();
            o_ = std::exchange(x.o_, logos_response_owner_t{});
        }
        return *this;
    }
    ~ResponseOwner() { clear(); }

    bool empty() const noexcept { return o_.release == nullptr; }

    // [SPEC INTERFACE §2.7.1] Releases what the owner holds; the owner is empty afterwards, so a
    // second call releases nothing.
    void clear() noexcept { logos_response_owner_clear(&o_); }

    // Gives the ownership right back as the C struct (to hand it on across the ABI).
    logos_response_owner_t release() noexcept { return std::exchange(o_, logos_response_owner_t{}); }

    // Where a C function writes an owner (a typed call's `response_owner` parameter). The owner must
    // be empty, so no right is lost.
    logos_response_owner_t* out() noexcept {
        LOGOS_SDK_REQUIRE(empty(), "ResponseOwner::out() on an owner that holds a response");
        return &o_;
    }

private:
    logos_response_owner_t o_{};
};

// A typed call's outputs (a C struct the caller allocates) with the owner of what they point to.
template <class Outputs>
    requires kCStruct<Outputs>
class TypedResponse {
public:
    TypedResponse() noexcept = default;
    TypedResponse(const TypedResponse&) = delete;
    TypedResponse& operator=(const TypedResponse&) = delete;
    TypedResponse(TypedResponse&& x) noexcept : outputs_(x.outputs_), owner_(std::move(x.owner_)) { x.outputs_ = Outputs{}; }
    TypedResponse& operator=(TypedResponse&& x) noexcept {
        if (this != &x) {
            clear();
            outputs_ = x.outputs_;
            owner_ = std::move(x.owner_);
            x.outputs_ = Outputs{};
        }
        return *this;
    }
    ~TypedResponse() { clear(); }

    // For the C call: where it writes its outputs and owner. Both must be in their empty state.
    Outputs* outputs_out() noexcept { return &outputs_; }
    logos_response_owner_t* owner_out() noexcept { return owner_.out(); }

    const Outputs& get() const noexcept { return outputs_; }
    const Outputs* operator->() const noexcept { return &outputs_; }
    bool holds() const noexcept { return !owner_.empty(); }

    // [SPEC INTERFACE §2.7.2] Clears the owner and resets every output as if by `{0}`; harmless
    // when already clear.
    void clear() noexcept {
        owner_.clear();
        outputs_ = Outputs{};
    }

private:
    Outputs outputs_{};
    ResponseOwner owner_;
};

// A serialized dispatch response, freed by the instance that produced it.
class DispatchBuffer {
public:
    using FreeFn = void (*)(logos_module_context_t*, void*);

    DispatchBuffer() noexcept = default;
    DispatchBuffer(logos_module_context_t* module, FreeFn free_fn, std::uint8_t* data, std::size_t len) noexcept
        : module_(module), free_(free_fn), data_(data), len_(len) {}

    DispatchBuffer(const DispatchBuffer&) = delete;
    DispatchBuffer& operator=(const DispatchBuffer&) = delete;
    DispatchBuffer(DispatchBuffer&& x) noexcept
        : module_(x.module_), free_(x.free_), data_(std::exchange(x.data_, nullptr)), len_(std::exchange(x.len_, 0)) {}
    DispatchBuffer& operator=(DispatchBuffer&& x) noexcept {
        if (this != &x) {
            reset();
            module_ = x.module_;
            free_ = x.free_;
            data_ = std::exchange(x.data_, nullptr);
            len_ = std::exchange(x.len_, 0);
        }
        return *this;
    }
    ~DispatchBuffer() { reset(); }

    std::span<const std::uint8_t> bytes() const noexcept { return bytes_view(data_, len_); }

    // [SPEC INTERFACE §2.7] Back to the instance's `_MODULE_free`; null is never passed.
    void reset() noexcept {
        if (data_ != nullptr && free_ != nullptr) free_(module_, data_);
        data_ = nullptr;
        len_ = 0;
    }

private:
    logos_module_context_t* module_ = nullptr;
    FreeFn free_ = nullptr;
    std::uint8_t* data_ = nullptr;
    std::size_t len_ = 0;
};

// The provider's dispatch response buffers.
inline constexpr std::size_t kResponseHeader = 16;  // [IMPL] the length, keeping malloc's alignment

// [SPEC INTERFACE §2.7] Copies a dispatch response into a buffer from the C allocator that
// `_MODULE_free` releases (`free_response`), and sets the outputs. On failure the outputs are untouched.
inline Expected<void, Failure> store_response(std::span<const std::uint8_t> response, std::uint8_t** out,
                                              std::size_t* out_len) noexcept {
    const std::size_t n = response.size();
    if (n > SIZE_MAX - kResponseHeader) return unexpected(Failure(ErrorCode::Module));
    void* base = std::malloc(kResponseHeader + n);
    if (base == nullptr) return unexpected(Failure(ErrorCode::Module));
    const std::uint64_t len = n;
    std::memcpy(base, &len, sizeof len);
    std::uint8_t* buffer = static_cast<std::uint8_t*>(base) + kResponseHeader;
    if (n > 0) std::memcpy(buffer, response.data(), n);
    *out = buffer;
    *out_len = n;
    return {};
}

// [SPEC INTERFACE §2.7] `_MODULE_free`: zeroes and releases a buffer from `store_response`; null is a
// no-op. Thread-safe: the buffers come from the C allocator.
inline void free_response(void* p) noexcept {
    if (p == nullptr) return;
    void* base = static_cast<std::uint8_t*>(p) - kResponseHeader;
    std::uint64_t len;
    std::memcpy(&len, base, sizeof len);
    secure_zero(base, kResponseHeader + static_cast<std::size_t>(len));
    std::free(base);
}

LOGOS_SDK_END

#endif  // LOGOS_SDK_OWNER_HPP
