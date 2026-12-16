// logos/sdk/task.hpp: C++20 coroutine `Task<T>` and per-instance suspended-frame tracker
// (stepSDK-plan.md §4.2, §3.3 step 4; Fable C1, S9).
//
// - `TaskTracker`: tracks every root coroutine frame launched on an instance so destroy step 4
//   (after sweep and SDK thread joins, before module destructor) destroys every still-suspended
//   frame cleanly.
// - `Task<T>` / `Task<void>`: move-only C++20 coroutine task type, compiling cleanly with both
//   exceptions enabled and `-fno-exceptions` across GCC 13-15 and Clang 18-21.
// - `spawn_root`: launches a `Task<void>` on an `Executor` (module thread in confined mode, lazy
//   service thread in shared mode) with frame tracking and exception-policy guarding.
#ifndef LOGOS_SDK_TASK_HPP
#define LOGOS_SDK_TASK_HPP

#include "config.hpp"
#include "executor.hpp"
#include "guard.hpp"
#include "runtime.hpp"

#include <atomic>
#include <coroutine>
#include <cstdlib>
#if LOGOS_SDK_EXCEPTIONS
#include <exception>
#endif
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

LOGOS_SDK_BEGIN

// Tracks root coroutine frames per instance so destroy step 4 destroys any still-suspended frames
// after the SDK's threads have joined and before the module destructor runs (Fable S9).
class TaskTracker {
public:
    TaskTracker() noexcept = default;
    TaskTracker(const TaskTracker&) = delete;
    TaskTracker& operator=(const TaskTracker&) = delete;
    ~TaskTracker() { destroy_all(); }

    bool register_handle(std::coroutine_handle<> h) noexcept {
        if (!h) return false;
        std::lock_guard<std::mutex> lock(m_);
        if (closed_) return false;
#if LOGOS_SDK_EXCEPTIONS
        try {
            frames_.insert(h.address());
        } catch (...) {
            return false;
        }
#else
        frames_.insert(h.address());
#endif
        live_tasks_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool unregister_handle(std::coroutine_handle<> h) noexcept {
        if (!h) return false;
        std::lock_guard<std::mutex> lock(m_);
        if (frames_.erase(h.address()) > 0) {
            live_tasks_.fetch_sub(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    // [Fable S9, S6 step 4] Destroys every remaining suspended frame on the destroy thread.
    void destroy_all() noexcept {
        std::vector<void*> to_destroy;
        {
            std::lock_guard<std::mutex> lock(m_);
            closed_ = true;
            to_destroy.reserve(frames_.size());
            for (void* p : frames_) to_destroy.push_back(p);
            frames_.clear();
            live_tasks_.store(0, std::memory_order_relaxed);
        }
        for (void* p : to_destroy) {
            auto h = std::coroutine_handle<>::from_address(p);
            catch_all([&] { h.destroy(); });
        }
    }

    std::uint64_t live_tasks() const noexcept { return live_tasks_.load(std::memory_order_relaxed); }

private:
    std::mutex m_;
    bool closed_ = false;
    std::unordered_set<void*> frames_;
    std::atomic<std::uint64_t> live_tasks_{0};
};

// Move-only C++20 coroutine task returning `T`.
template <class T = void>
class Task {
public:
    struct promise_type {
        std::optional<T> value;
#if LOGOS_SDK_EXCEPTIONS
        std::exception_ptr exception;
#endif
        std::coroutine_handle<> continuation{};
        void (*erase)(T&) noexcept = nullptr;

        promise_type() noexcept = default;
        promise_type(const promise_type&) = delete;
        promise_type& operator=(const promise_type&) = delete;
        ~promise_type() {
            if (erase != nullptr && value.has_value()) erase(*value);
        }

        Task get_return_object() noexcept {
            return Task(std::coroutine_handle<promise_type>::from_promise(*this));
        }
        std::suspend_always initial_suspend() const noexcept { return {}; }

        struct FinalAwaiter {
            bool await_ready() const noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                if (h.promise().continuation) return h.promise().continuation;
                return std::noop_coroutine();
            }
            void await_resume() const noexcept {}
        };
        FinalAwaiter final_suspend() const noexcept { return {}; }

        void return_value(T v) noexcept(std::is_nothrow_move_constructible_v<T>) { value.emplace(std::move(v)); }

        void unhandled_exception() noexcept {
#if LOGOS_SDK_EXCEPTIONS
            exception = std::current_exception();
#else
            std::abort();
#endif
        }
    };

    Task() noexcept = default;
    explicit Task(std::coroutine_handle<promise_type> h) noexcept : h_(h) {}
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;
    Task(Task&& o) noexcept : h_(std::exchange(o.h_, {})) {}
    Task& operator=(Task&& o) noexcept {
        if (this != &o) {
            if (h_) h_.destroy();
            h_ = std::exchange(o.h_, {});
        }
        return *this;
    }
    ~Task() {
        if (h_) h_.destroy();
    }

    explicit operator bool() const noexcept { return h_ != nullptr; }

    struct Awaiter {
        std::coroutine_handle<promise_type> h;
        bool await_ready() const noexcept { return !h || h.done(); }
        std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
            h.promise().continuation = caller;
            return h;
        }
        T await_resume() {
#if LOGOS_SDK_EXCEPTIONS
            if (h.promise().exception) std::rethrow_exception(h.promise().exception);
#endif
            return std::move(*h.promise().value);
        }
    };

    Awaiter operator co_await() && noexcept { return Awaiter{h_}; }

    // The SDK's own await of a task it keeps, and the value the await moved from: a marked payload's
    // bytes may be left in it (INTERFACE §1.4.1).
    Awaiter by_reference() noexcept { return Awaiter{h_}; }
    T* value() noexcept {
        return h_ && h_.done() && h_.promise().value.has_value() ? std::addressof(*h_.promise().value) : nullptr;
    }
    // Where the SDK does not keep the task: `fn` erases what the value holds when the task goes.
    void erase_at_end(void (*fn)(T&) noexcept) noexcept {
        if (h_) h_.promise().erase = fn;
    }

private:
    std::coroutine_handle<promise_type> h_{};
};

template <>
class Task<void> {
public:
    struct promise_type {
#if LOGOS_SDK_EXCEPTIONS
        std::exception_ptr exception;
#endif
        std::coroutine_handle<> continuation{};

        Task get_return_object() noexcept {
            return Task(std::coroutine_handle<promise_type>::from_promise(*this));
        }
        std::suspend_always initial_suspend() const noexcept { return {}; }

        struct FinalAwaiter {
            bool await_ready() const noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                if (h.promise().continuation) return h.promise().continuation;
                return std::noop_coroutine();
            }
            void await_resume() const noexcept {}
        };
        FinalAwaiter final_suspend() const noexcept { return {}; }

        void return_void() const noexcept {}

        void unhandled_exception() noexcept {
#if LOGOS_SDK_EXCEPTIONS
            exception = std::current_exception();
#else
            std::abort();
#endif
        }
    };

    Task() noexcept = default;
    explicit Task(std::coroutine_handle<promise_type> h) noexcept : h_(h) {}
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;
    Task(Task&& o) noexcept : h_(std::exchange(o.h_, {})) {}
    Task& operator=(Task&& o) noexcept {
        if (this != &o) {
            if (h_) h_.destroy();
            h_ = std::exchange(o.h_, {});
        }
        return *this;
    }
    ~Task() {
        if (h_) h_.destroy();
    }

    explicit operator bool() const noexcept { return h_ != nullptr; }

    struct Awaiter {
        std::coroutine_handle<promise_type> h;
        bool await_ready() const noexcept { return !h || h.done(); }
        std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
            h.promise().continuation = caller;
            return h;
        }
        void await_resume() {
#if LOGOS_SDK_EXCEPTIONS
            if (h.promise().exception) std::rethrow_exception(h.promise().exception);
#endif
        }
    };

    Awaiter operator co_await() && noexcept { return Awaiter{h_}; }

private:
    std::coroutine_handle<promise_type> h_{};
};

namespace detail {

// Internal self-destroying tracked root coroutine used by `spawn_root`.
struct TrackedRoot {
    struct promise_type {
        TaskTracker* tracker = nullptr;
        FailedState* failed = nullptr;
        PanicReportFn on_panic = nullptr;
        void* panic_ctx = nullptr;
        std::string method;

        TrackedRoot get_return_object() noexcept {
            return TrackedRoot{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() const noexcept { return {}; }

        struct FinalAwaiter {
            bool await_ready() const noexcept { return false; }
            bool await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                if (h.promise().tracker != nullptr) h.promise().tracker->unregister_handle(h);
                return false;  // do not suspend: runtime destroys frame immediately
            }
            void await_resume() const noexcept {}
        };
        FinalAwaiter final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}

        void unhandled_exception() noexcept {
#if LOGOS_SDK_EXCEPTIONS
            if (failed != nullptr) {
                const detail::PanicText reason(method);
                failed->mark_failed(reason.view());
                detail::note_caught(method);
                if (on_panic != nullptr) on_panic(panic_ctx, method);
            }
#else
            std::abort();
#endif
        }
    };

    std::coroutine_handle<promise_type> h;
};

inline TrackedRoot make_tracked_root(Task<void> inner) {
    co_await std::move(inner);
}

}  // namespace detail

// Registers `task` with `tracker` and posts its initial resume to `executor`.
// Returns false (destroying the frame immediately) if `tracker` or `executor` is closed.
inline bool spawn_root(Task<void> task, TaskTracker& tracker, Executor& executor, FailedState* failed = nullptr,
                       PanicReportFn on_panic = nullptr, void* panic_ctx = nullptr,
                       std::string_view method = "async_task") noexcept {
    if (!task) return false;
    detail::TrackedRoot root{nullptr};
    const bool created = catch_all([&] {
        root = detail::make_tracked_root(std::move(task));
        root.h.promise().tracker = &tracker;
        root.h.promise().failed = failed;
        root.h.promise().on_panic = on_panic;
        root.h.promise().panic_ctx = panic_ctx;
        root.h.promise().method.assign(method);
    });
    if (!created || !root.h) {
        // (A429-SC-09) The frame may be made already, holding the task: the method name's copy is the one `new`
        // after it. Destroyed at its initial suspension, it destroys the task.
        if (root.h) root.h.destroy();
        return false;
    }
    if (!tracker.register_handle(root.h)) {
        root.h.destroy();
        return false;
    }
    const auto h = root.h;
    if (!executor.post(Closure([h] { h.resume(); }))) {
        if (tracker.unregister_handle(h)) h.destroy();
        return false;
    }
    return true;
}

LOGOS_SDK_END

#endif  // LOGOS_SDK_TASK_HPP
