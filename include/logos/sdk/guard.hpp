// logos/sdk/guard.hpp: the exception policy's catch, and the failed state it keeps [G611, G612].
//
// The owner's answer to Q4, (a): a caught exception answers the call MODULE_ERROR, marks the instance
// failed, so that every later call answers MODULE_ERROR, and calls Runtime Control `report_failure`
// once. C1 builds the catch and the failed state; the report is C4's, on a minimal prepared call
// (stepSDK-plan.md §3.4, §7.1; Fable S4). `FailedState` keeps the first failure's reason, the
// report's fixed text, and records that one report is due; `take_report` hands it out once.
//
// What a failure carries (Fable P7; G612): fixed text and the method's name, the shared wording of
// §3.4 ("panic in `<method>`"), never the exception's `what()`, which can hold anything the code
// formatted into it. Standard error gets one fixed line, without `what()` either.
//
// With exceptions off (`-fno-exceptions`, G616) nothing can be thrown, so nothing is caught; the
// failed state is still checked. An allocation failure then ends the process, and Q4 (a) cannot
// cover it (stepSDK-plan.md §4.1).
//
// What the SDK cannot catch, and which ends the process: an exception thrown while another unwinds
// or from a destructor run by that unwinding, an exception whose own destructor throws, a stack
// overflow, and anything the C++ runtime turns into `std::terminate`. A module that may meet these is
// placed in a process of its own (§3.4). `on_terminate` keeps the exception's text out of it.
#ifndef LOGOS_SDK_GUARD_HPP
#define LOGOS_SDK_GUARD_HPP

#include "abi.hpp"
#include "config.hpp"
#include "failure.hpp"
#include "utf8.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

// Whether the library pins itself for its terminate handler (`detail::keep_library_loaded`): on Linux, macOS
// and Windows, where a loader can open a module library and close it again. Not on Android and
// iOS [DECISIONS G106, G900]: there a module library is linked into the app, the only process there is,
// which loads it once and never closes it; and a phone's library calls no `dlopen` (G900's refusals).
#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
#define LOGOS_SDK_PINS_LIBRARY 0
#else
#define LOGOS_SDK_PINS_LIBRARY 1
#endif

#if defined(_WIN32)
#include "win32.hpp"
#elif LOGOS_SDK_PINS_LIBRARY
#include <dlfcn.h>
#if defined(__linux__)
#include <sys/auxv.h>
#endif
#endif

LOGOS_SDK_BEGIN

// One module instance's failed state. Safe from any thread; nothing here allocates.
class FailedState {
public:
    bool failed() const noexcept { return failed_.load(std::memory_order_acquire); }

    // Marks the instance failed with `reason` (cut to 512 bytes at a UTF-8 boundary). True for the
    // first failure only, which is the one that reports; a later one keeps the first reason.
    bool mark_failed(std::string_view reason = {}) noexcept {
        if (failed_.exchange(true, std::memory_order_acq_rel)) return false;
        const std::size_t n = utf8_cut(reason, kMaxMessageBytes);
        if (n > 0) std::memcpy(reason_, reason.data(), n);
        reason_len_ = n;
        reason_set_.store(true, std::memory_order_release);
        report_due_.store(true, std::memory_order_release);
        return true;
    }

    // [G611] The first failure's reason, the report's fixed text. Empty until it is recorded, which
    // may lag `failed()` by the first failure's own few instructions.
    std::string_view reason() const noexcept {
        if (!reason_set_.load(std::memory_order_acquire)) return {};
        return {reason_, reason_len_};
    }

    // [G611] The one `report_failure` due, handed out once (C4 makes the report).
    bool take_report() noexcept { return report_due_.exchange(false, std::memory_order_acq_rel); }

private:
    std::atomic<bool> failed_{false};
    std::atomic<bool> reason_set_{false};
    std::atomic<bool> report_due_{false};
    char reason_[kMaxMessageBytes] = {};
    std::size_t reason_len_ = 0;
};

// [IMPL] The method name in a failure's text, bounded: the bare names of a contract are short, but
// the text must stay within the message limit whatever it is given.
inline constexpr std::size_t kMaxMethodInText = 200;

// [G612] The report reason of a caught exception: fixed text and the method's name, the same text as
// the failed call's message (`guarded`).
inline std::string panic_text(std::string_view method) {
    std::string s = "panic in `";
    s.append(clip_utf8(method, kMaxMethodInText));
    s += '`';
    return s;
}

// [G612] What a failed instance answers to every later call.
inline constexpr std::string_view kFailedInstanceText = "the module instance has failed";

namespace detail {

// `panic_text(method)` written into `buf` without allocating.
struct PanicText {
    char buf[10 + kMaxMethodInText + 1];
    std::size_t len = 0;
    explicit PanicText(std::string_view method) noexcept {
        const std::string_view m = clip_utf8(method, kMaxMethodInText);
        std::memcpy(buf, "panic in `", 10);
        if (!m.empty()) std::memcpy(buf + 10, m.data(), m.size());
        buf[10 + m.size()] = '`';
        len = 10 + m.size() + 1;
    }
    std::string_view view() const noexcept { return {buf, len}; }
};

// One fixed line: the method's name and what follows, never `what()` (Fable P7).
inline void note_caught(std::string_view method, const char* then = "the module instance is failed") noexcept {
    const std::string_view m = clip_utf8(method, kMaxMethodInText);
    std::fprintf(stderr, "logos-sdk-cpp: an exception escaped `%.*s`; %s\n", static_cast<int>(m.size()), m.data(),
                 then);
}

// This thread is in code this library guards: a body under one of the functions below, or an SDK thread.
struct GuardedScope {
    static inline thread_local unsigned depth = 0;
    GuardedScope() noexcept { ++depth; }
    ~GuardedScope() { --depth; }
    GuardedScope(const GuardedScope&) = delete;
    GuardedScope& operator=(const GuardedScope&) = delete;
};

inline std::atomic<std::terminate_handler> previous_terminate{nullptr};

// [SPEC INTERFACE l.375] The C++ runtimes' own handler writes the exception's `what()` to standard error,
// which is the daemon's log for a hosted module.
[[noreturn]] inline void on_terminate() noexcept {
    if (GuardedScope::depth > 0) fatal("std::terminate in guarded code");
    if (const std::terminate_handler before = previous_terminate.load(std::memory_order_acquire)) before();
    std::abort();
}

#if LOGOS_SDK_PINS_LIBRARY
// Where the process shares a C++ runtime, it or a later library's handler may lead to this one for as long as
// the process lives. A conforming host never unmaps a module (RUNTIME l.370): this is for one that does.
// On Windows a module has a C++ runtime of its own, and the pin keeps its thread storage: a thread of the host
// that called the module may end after the module was closed.
inline bool keep_library_loaded() noexcept {
#if defined(_WIN32)
    return win32::pin_library_of(reinterpret_cast<const void*>(&on_terminate));
#else
    Dl_info self{};
    if (dladdr(reinterpret_cast<const void*>(&on_terminate), &self) == 0) return false;
#if defined(__linux__)
    // The main program is never unmapped, and cannot be opened by its name.
    Dl_info program{};
    if (dladdr(reinterpret_cast<const void*>(getauxval(AT_PHDR)), &program) != 0 && program.dli_fbase == self.dli_fbase)
        return true;
#endif
    return self.dli_fname != nullptr &&
           dlopen(self.dli_fname, RTLD_LAZY | RTLD_NOLOAD | RTLD_NODELETE) != nullptr;
#endif
}
#endif

}  // namespace detail

// [IMPL] Sets `on_terminate`, once for this library; `_MODULE_init` calls it. The handler is the C++
// runtime's, which is this library's own or the process's: `on_terminate` decides only for threads in this
// library's guarded code and leaves the others to the handler before it. The library then stays loaded;
// false, and nothing is set, when that cannot be had. `stays_loaded` says it is known to: the main program.
// Where the library does not pin itself (`LOGOS_SDK_PINS_LIBRARY`) the handler is set without it.
// A thread of the module's own is not guarded: what it lets escape is written as before.
inline bool install_terminate_handler([[maybe_unused]] bool stays_loaded = false) noexcept {
    static const bool installed = [&]() noexcept {
#if LOGOS_SDK_PINS_LIBRARY
        if (!stays_loaded && !detail::keep_library_loaded()) return false;
#endif
        detail::previous_terminate.store(std::get_terminate(), std::memory_order_release);
        detail::previous_terminate.store(std::set_terminate(&detail::on_terminate), std::memory_order_release);
        return true;
    }();
    return installed;
}

// Runs `body`, catching everything it throws. True when it returned, false when it threw (and so
// never with exceptions off). For the paths with no instance to fail, such as `init` (§3.4: an
// exception during `init` fails `init` and makes no report) and the author's `destroy` (logged).
template <class F>
bool catch_all(F&& body) noexcept {
    const detail::GuardedScope guarded;
#if LOGOS_SDK_EXCEPTIONS
    try {
        std::forward<F>(body)();
        return true;
    } catch (...) {
        return false;
    }
#else
    std::forward<F>(body)();
    return true;
#endif
}

// [G611] An exported entry's body under the policy. `body` returns the entry's `logos_result_t`.
// - A failed instance answers MODULE_ERROR without running `body`.
// - An exception escaping `body` answers MODULE_ERROR with `panic_text(method)` and fails the
//   instance; the first such failure leaves one report due.
template <class F>
    requires std::is_invocable_r_v<logos_result_t, F&>
logos_result_t guarded(FailedState& state, std::string_view method, F&& body) noexcept {
    if (state.failed()) return text_result(ErrorCode::Module, {kFailedInstanceText});
    const detail::GuardedScope in_guarded;
#if LOGOS_SDK_EXCEPTIONS
    try {
        return body();
    } catch (...) {
    }
    // Outside the handler: the exception object is gone before anything else runs.
    // The status is written without allocating, so no second failure can follow the first.
    const detail::PanicText reason(method);
    state.mark_failed(reason.view());
    detail::note_caught(method);
    return text_result(ErrorCode::Module, {reason.view()});
#else
    (void)method;
    return body();
#endif
}

// [G611] A body that is not an entry, such as a closure on an SDK thread: an exception fails the
// instance, and nothing is returned to anyone. False when it threw or the instance had failed.
template <class F>
bool guarded_void(FailedState& state, std::string_view method, F&& body) noexcept {
    if (state.failed()) return false;
    if (catch_all(std::forward<F>(body))) return true;
    state.mark_failed(detail::PanicText(method).view());
    detail::note_caught(method);
    return false;
}

// [G611; stepSDK-plan.md §3.4] The author's `init` under the policy: an exception fails `init`
// with MODULE_ERROR and fixed text ("panic in `init`"); there is no instance yet, so none is failed
// and no report is made.
template <class F>
    requires std::is_invocable_r_v<logos_result_t, F&>
logos_result_t guarded_init(F&& body) noexcept {
    const detail::GuardedScope in_guarded;
#if LOGOS_SDK_EXCEPTIONS
    try {
        return body();
    } catch (...) {
    }
    detail::note_caught("init", "init fails");
    return text_result(ErrorCode::Module, {"panic in `init`"});
#else
    return body();
#endif
}

// [G611; stepSDK-plan.md §3.4] The author's `destroy` under the policy: an exception is logged
// (one fixed line) and destroy goes on to completion; nothing is returned to anyone. True when it
// returned.
template <class F>
bool guarded_destroy(F&& body) noexcept {
    if (catch_all(std::forward<F>(body))) return true;
    detail::note_caught("destroy", "destroy goes on");
    return false;
}

LOGOS_SDK_END

#endif  // LOGOS_SDK_GUARD_HPP
