// logos/sdk/failure.hpp: invocation failures (INTERFACE §4.6, §5.1) and the diagnostics a returned
// `logos_result_t` points at (INTERFACE §2.7).
//
// - `Failure` owns its code, message and detail. Copying one out of a `logos_result_t` is how a
//   caller keeps diagnostics past the next call on its thread (§2.7; stepSDK-plan.md §4.2). An empty
//   detail is no detail: §5.1 allows only 1 to 4096 bytes, and the C status carries NULL and 0
//   [IMPL; a vector rather than an optional one, which gcc 13 to 15 warn about at -O2 in every
//   translation unit that destroys a `Failure`].
// - `failure_result` turns a failure into the status an entry returns. As the kit does
//   (`kitrt.normalizedFailure`, `failureResult`; I71): the message is cut to 512 bytes at a UTF-8
//   boundary, and a failure that is not a valid status (code OK or unallocated, a NUL or invalid
//   UTF-8 in the message, detail its code does not allow) becomes MODULE_ERROR without diagnostics.
// - The message and detail live in this library's per-thread storage until the next entry into it
//   on that thread clears them (`clear_last_failure`, the first thing every exported entry does).
//   The SDK is header-only with hidden visibility, so each module library has its own storage.
// - [G276] A failure's text may hold a marked payload's text: every copy is wiped once used, a
//   `Failure` wipes itself when destroyed or moved from, and the per-thread storage is wiped before
//   each reuse and when the thread ends.
#ifndef LOGOS_SDK_FAILURE_HPP
#define LOGOS_SDK_FAILURE_HPP

#include "abi.hpp"
#include "cbor.hpp"
#include "config.hpp"
#include "expected.hpp"
#include "utf8.hpp"
#include "wipe.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

LOGOS_SDK_BEGIN

// [ROUTE-LEASE R7] Why this SDK refused a blocking call before it asked the binding. The code is NOT_READY, as when a
// handle refused, but a route lease's retry goes by the cause.
enum class OwnRefusal : std::uint8_t {
    None,     // not such a refusal
    Thread,   // the calling thread may not block: another handle is refused as well
    Handler,  // made inside a handler of the handle's own route: another handle may take it
};

struct Failure {
    ErrorCode code = ErrorCode::Module;
    std::optional<std::string> message;
    std::vector<std::uint8_t> detail;  // an encoded `logos.invalid_params_detail`; empty: none
    OwnRefusal own_refusal = OwnRefusal::None;

    Failure() = default;
    explicit Failure(ErrorCode c) : code(c) {}
    Failure(ErrorCode c, std::string m) : code(c), message(std::move(m)) {}
    Failure(ErrorCode c, std::string m, std::vector<std::uint8_t> d)
        : code(c), message(std::move(m)), detail(std::move(d)) {}
    static Failure refused_here(OwnRefusal why, std::string m) {
        Failure f(ErrorCode::NotReady, std::move(m));
        f.own_refusal = why;
        return f;
    }

    Failure(const Failure&) = default;
    Failure& operator=(const Failure& o) {
        if (this != &o) {
            wipe_all();
            code = o.code;
            message = o.message;
            detail = o.detail;
            own_refusal = o.own_refusal;
        }
        return *this;
    }
    Failure(Failure&& o) noexcept
        : code(o.code), message(std::move(o.message)), detail(std::move(o.detail)), own_refusal(o.own_refusal) {
        o.wipe_all();
    }
    Failure& operator=(Failure&& o) noexcept {
        if (this != &o) {
            wipe_all();
            code = o.code;
            message = std::move(o.message);
            detail = std::move(o.detail);
            own_refusal = o.own_refusal;
            o.wipe_all();
        }
        return *this;
    }
    ~Failure() { wipe_all(); }

    void wipe_all() noexcept {
        wipe(message);
        wipe(detail);
    }

    // [SPEC INTERFACE §2.7] A copy of a returned failure's diagnostics, made before the next call on
    // the thread. A message longer than the limit is cut at a UTF-8 boundary, and detail longer than
    // the limit is dropped [IMPL]: the copy is bounded whatever the implementation returned.
    static Failure from_result(const logos_result_t& r) {
        Failure f(from_c(r.code));
        if (r.message != nullptr) {
            std::size_t n = 0;
            while (n <= kMaxMessageBytes && r.message[n] != '\0') ++n;
            const std::string_view m(r.message, n);
            f.message.emplace(clip_utf8(m, kMaxMessageBytes));
        }
        if (r.detail != nullptr && r.detail_len > 0 && r.detail_len <= kMaxDetailBytes) {
            f.detail.assign(r.detail, r.detail + r.detail_len);
        }
        return f;
    }
};

template <class T>
using Result = Expected<T, Failure>;

inline Failure module_error(std::string message) { return Failure(ErrorCode::Module, std::move(message)); }

// [SPEC INTERFACE §5.1] `logos.invalid_params_reason`.
enum class InvalidParamsReason : std::uint8_t {
    MalformedCbor,
    NonDeterministicCbor,
    SchemaMismatch,
    ConfigurationSchemaMismatch,
};

// The reason literals, from the C header (`logos_types.h` writes them from the common schema).
constexpr std::string_view reason_text(InvalidParamsReason r) noexcept {
    switch (r) {
        case InvalidParamsReason::MalformedCbor: return LOGOS_INVALID_PARAMS_REASON_ARM_0_LITERAL;
        case InvalidParamsReason::SchemaMismatch: return LOGOS_INVALID_PARAMS_REASON_ARM_1_LITERAL;
        case InvalidParamsReason::NonDeterministicCbor: return LOGOS_INVALID_PARAMS_REASON_ARM_2_LITERAL;
        case InvalidParamsReason::ConfigurationSchemaMismatch: return LOGOS_INVALID_PARAMS_REASON_ARM_3_LITERAL;
    }
    return {};
}

// One `logos.invalid_params_path_segment`: a map key (`tstr`) or a list index (`uint64`).
struct PathSegment {
    bool is_index = false;
    std::string key;
    std::uint64_t index = 0;

    static PathSegment of_key(std::string k) { return PathSegment{false, std::move(k), 0}; }
    static PathSegment of_index(std::uint64_t i) { return PathSegment{true, {}, i}; }
};

namespace detail {

inline cbor::Value detail_value(InvalidParamsReason reason, const std::vector<PathSegment>* path) {
    std::vector<cbor::Entry> entries;
    entries.push_back(cbor::Entry{cbor::Value::text("reason"), cbor::Value::text(reason_text(reason))});
    if (path != nullptr) {
        std::vector<cbor::Value> segs;
        segs.reserve(path->size());
        for (const PathSegment& s : *path)
            segs.push_back(s.is_index ? cbor::Value::uint(s.index) : cbor::Value::text(s.key));
        entries.push_back(cbor::Entry{cbor::Value::text("path"), cbor::Value::array(std::move(segs))});
    }
    return cbor::Value::map(std::move(entries));
}

}  // namespace detail

// [SPEC INTERFACE §5.1] The encoded `logos.invalid_params_detail`. A path that would take the detail
// past 4096 bytes is left out, since the path is optional [IMPL, as the kit's `invalidParamsDetail`].
inline std::vector<std::uint8_t> invalid_params_detail(InvalidParamsReason reason) {
    return cbor::encode(detail::detail_value(reason, nullptr));
}

inline std::vector<std::uint8_t> invalid_params_detail(InvalidParamsReason reason, const std::vector<PathSegment>& path) {
    cbor::Value v = detail::detail_value(reason, &path);
    std::vector<std::uint8_t> full = cbor::encode(v);
    wipe(v);
    if (full.size() <= kMaxDetailBytes) return full;
    wipe(full);
    return invalid_params_detail(reason);
}

// [SPEC INTERFACE §5.1] Encodes `logos.invalid_params_detail` directly from a validator's CBOR
// path, matching the kit's `invalidParamsDetail` byte for byte.
inline std::vector<std::uint8_t> invalid_params_detail(InvalidParamsReason reason,
                                                       const std::vector<cbor::Value>& path) {
    std::vector<cbor::Entry> entries;
    entries.push_back(cbor::Entry{cbor::Value::text("reason"), cbor::Value::text(reason_text(reason))});
    entries.push_back(cbor::Entry{cbor::Value::text("path"), cbor::Value::array(path)});
    cbor::Value v = cbor::Value::map(std::move(entries));
    std::vector<std::uint8_t> full = cbor::encode(v);
    wipe(v);
    if (full.size() <= kMaxDetailBytes) return full;
    wipe(full);
    return invalid_params_detail(reason);
}

inline Failure invalid_params(InvalidParamsReason reason, std::string message) {
    return Failure(ErrorCode::InvalidParams, std::move(message), invalid_params_detail(reason));
}

inline Failure invalid_params(InvalidParamsReason reason, const std::vector<PathSegment>& path, std::string message) {
    return Failure(ErrorCode::InvalidParams, std::move(message), invalid_params_detail(reason, path));
}

namespace detail {

// [SPEC INTERFACE §5.1] Is `v` a `logos.invalid_params_detail`: a map with `reason` (one of the four
// literals) and an optional `path` of `tstr` or `uint64` segments, and nothing else. Hand-written
// for this one common type [IMPL]; the rendered common schema replaces it once C2's renderer reads
// the shipped system descriptions (stepSDK-plan.md §2.3).
inline bool is_tstr(const cbor::Value& v) noexcept {
    if (!v.is(cbor::Kind::Text) || !v.valid_utf8()) return false;
    for (std::uint8_t b : v.data())
        if (b == 0) return false;  // INTERFACE l.476: no U+0000 in a tstr
    return true;
}

inline bool is_invalid_params_detail(const cbor::Value& v) noexcept {
    if (!v.is(cbor::Kind::Map)) return false;
    bool has_reason = false;
    for (const cbor::Entry& e : v.entries()) {
        if (!e.key.is(cbor::Kind::Text)) return false;
        const std::string_view k = e.key.text_view();
        if (k == "reason") {
            if (!is_tstr(e.value)) return false;
            const std::string_view r = e.value.text_view();
            if (r != reason_text(InvalidParamsReason::MalformedCbor) &&
                r != reason_text(InvalidParamsReason::NonDeterministicCbor) &&
                r != reason_text(InvalidParamsReason::SchemaMismatch) &&
                r != reason_text(InvalidParamsReason::ConfigurationSchemaMismatch))
                return false;
            has_reason = true;
        } else if (k == "path") {
            if (!e.value.is(cbor::Kind::Array)) return false;
            for (const cbor::Value& s : e.value.items())
                if (!s.is(cbor::Kind::Uint) && !is_tstr(s)) return false;
        } else {
            return false;
        }
    }
    return has_reason;
}

}  // namespace detail

// [SPEC INTERFACE §5.1] Detail is allowed only for INVALID_PARAMS: 1 to 4096 bytes holding exactly
// one Logos deterministic-CBOR `logos.invalid_params_detail`. Null when it is; else what is wrong.
inline const char* detail_problem(ErrorCode code, std::span<const std::uint8_t> detail) {
    if (code != ErrorCode::InvalidParams) return "only INVALID_PARAMS carries detail";
    if (detail.empty() || detail.size() > kMaxDetailBytes) return "detail is not 1 to 4096 bytes";
    auto v = cbor::decode(detail);
    if (!v) return "detail is not one deterministic CBOR value";
    const bool ok = detail::is_invalid_params_detail(*v);
    wipe(*v);  // [G276] a copy of the detail, which may be a marked method's
    return ok ? nullptr : "detail is not a logos.invalid_params_detail";
}

// [SPEC INTERFACE §5.1] Is `f` a valid invocation failure: a nonzero allocated code, a message of
// at most 512 UTF-8 bytes with no NUL, and only the detail its code allows. Null when it is.
inline const char* failure_problem(const Failure& f) {
    const int c = static_cast<int>(f.code);
    if (c == LOGOS_OK || !is_allocated(c)) return "not a nonzero allocated code";
    if (f.message.has_value()) {
        const std::string& m = *f.message;
        if (m.size() > kMaxMessageBytes) return "the message is longer than 512 bytes";
        if (!is_valid_utf8(m)) return "the message is not UTF-8";
        if (m.find('\0') != std::string::npos) return "the message holds a NUL";
    }
    if (!f.detail.empty()) return detail_problem(f.code, f.detail);
    return nullptr;
}

// [SPEC INTERFACE §2.7, §5.1] `f` as a status carries it: the message cut to 512 bytes at a UTF-8
// boundary; a failure that is still not valid becomes MODULE_ERROR without diagnostics (I71).
inline Failure normalized(Failure f) {
    if (f.message.has_value() && f.message->size() > kMaxMessageBytes) {
        const std::size_t n = utf8_cut(*f.message, kMaxMessageBytes);
        // Shortened in place: the cut tail stays in the capacity the wipe reaches (G276).
        f.message->resize(n);
    }
    if (failure_problem(f) != nullptr) {
        f.wipe_all();
        return Failure(ErrorCode::Module);
    }
    return f;
}

namespace detail {

// This library's diagnostics for the calling thread. Wiped before each reuse and when the thread
// ends (the kit's `releaseLastFailure`), since the system frees thread storage without zeroing it.
struct LastFailure {
    char message[kMaxMessageBytes + 1];
    std::uint8_t detail[kMaxDetailBytes];
    std::size_t message_used = 0;
    std::size_t detail_used = 0;

    void clear() noexcept {
        if (message_used > 0) {
            secure_zero(message, message_used);
            message_used = 0;
        }
        if (detail_used > 0) {
            secure_zero(detail, detail_used);
            detail_used = 0;
        }
    }
    ~LastFailure() { clear(); }
};

inline LastFailure& last_failure() noexcept {
    static thread_local LastFailure storage;
    return storage;
}

}  // namespace detail

// [SPEC INTERFACE §2.7] Ends the lifetime of this thread's last diagnostics. Every exported entry
// calls it first. A procedure a binding runs (an event handler, a completion) does not: it may run
// nested inside one of this library's entries, whose diagnostics it must not clear (the kit's
// `lcnCallback` rule).
inline void clear_last_failure() noexcept { detail::last_failure().clear(); }

// [SPEC INTERFACE §2.7, §5.1, §5.2] The status of a failed call, its message and detail in this
// thread's storage. A failure that is not a valid status becomes MODULE_ERROR without diagnostics.
inline logos_result_t failure_result(Failure f) noexcept {
#if LOGOS_SDK_EXCEPTIONS
    // Checking the detail allocates; if that fails, the status is MODULE_ERROR without diagnostics.
    Failure n;
    try {
        n = normalized(std::move(f));
    } catch (...) {
        n = Failure(ErrorCode::Module);
    }
#else
    Failure n = normalized(std::move(f));
#endif
    detail::LastFailure& lf = detail::last_failure();
    lf.clear();
    logos_result_t r{to_c(n.code), nullptr, nullptr, 0};
    if (n.message.has_value()) {
        const std::string& m = *n.message;
        std::memcpy(lf.message, m.data(), m.size());
        lf.message[m.size()] = '\0';
        lf.message_used = m.size() + 1;
        r.message = lf.message;
    }
    if (!n.detail.empty()) {
        const std::vector<std::uint8_t>& d = n.detail;
        std::memcpy(lf.detail, d.data(), d.size());
        lf.detail_used = d.size();
        r.detail = lf.detail;
        r.detail_len = d.size();
    }
    return r;  // `n` wipes itself
}

// [SPEC INTERFACE §2.7, §5.1] A failure status whose message is written straight into this thread's
// storage from `parts`, joined: no allocation, for the paths that must not fail (the exception
// policy, out of memory). The message is cut to 512 bytes at a UTF-8 boundary; if the code is not a
// valid failure code, or the text holds a NUL or is not UTF-8, the status is MODULE_ERROR without
// diagnostics.
inline logos_result_t text_result(ErrorCode code, std::initializer_list<std::string_view> parts) noexcept {
    detail::LastFailure& lf = detail::last_failure();
    lf.clear();
    const int c = static_cast<int>(code);
    if (c == LOGOS_OK || !is_allocated(c)) return logos_result_t{LOGOS_ERR_MODULE, nullptr, nullptr, 0};
    // Up to one byte past the limit is copied, so the cut can see whether it falls inside a sequence.
    std::size_t n = 0;
    for (std::string_view p : parts) {
        const std::size_t room = kMaxMessageBytes + 1 - n;
        const std::size_t take = p.size() <= room ? p.size() : room;
        std::memcpy(lf.message + n, p.data(), take);
        n += take;
        if (n == kMaxMessageBytes + 1) break;
    }
    const std::size_t written = n;
    n = utf8_cut(std::string_view(lf.message, n), kMaxMessageBytes);
    lf.message_used = written > n + 1 ? written : n + 1;  // all of it is wiped at the next clear
    const std::string_view m(lf.message, n);
    if (m.find('\0') != std::string_view::npos || !is_valid_utf8(m)) {
        lf.clear();
        return logos_result_t{LOGOS_ERR_MODULE, nullptr, nullptr, 0};
    }
    lf.message[n] = '\0';
    return logos_result_t{to_c(code), lf.message, nullptr, 0};
}

LOGOS_SDK_END

#endif  // LOGOS_SDK_FAILURE_HPP
