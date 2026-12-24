// logos/sdk/runtime.hpp: C4 threading, confined mode, publisher, lazy service thread, release set,
// minimal prepared `report_failure`, and blocking lanes (stepSDK-plan.md §3.3, §3.4, §3.5, §4.2).
//
// - `ModuleThread` & `Poster`: single-thread confined executor with post gate (G440) that refuses
//   posts after destroy and drops closures where posted, plus fatal abort on self-destroy (G338/G613).
// - `ConfinedPublisher`: dedicated publisher thread with G337 bounds (64 events OR 1 MiB queued
//   payload bytes), `publish_async` completion delivery, callback refusal counters, and
//   drain-before-join at destroy (`destroy_order`).
// - `LazyServiceThread`: per-instance serial executor started on first need (Fable S8/S10) for
//   shared-mode coroutine resumes, handed-off releases, and deferred `report_failure`.
// - `ReleaseSet` & `PreparedReportEntry`: one-releaser-per-entry (Fable S7), hand-off release off
//   completion callbacks (IF l.2043), `in_op` synchronization (IF l.2039), sweep at destroy (IF l.2005).
// - `Lane`: named blocking worker pools with `FullQueuePolicy::{Wait, Refuse}` and
//   `DestroyPolicy::{Join, Detach}`, queued-job cancellation (`CANCELLED`), failed-instance draining
//   (`MODULE_ERROR`), and destroy step 3 close + drain (`NOT_READY`) + join.
#ifndef LOGOS_SDK_RUNTIME_HPP
#define LOGOS_SDK_RUNTIME_HPP

#include "abi.hpp"
#include "cbor.hpp"
#include "config.hpp"
#include "executor.hpp"
#include "expected.hpp"
#include "failure.hpp"
#include "guard.hpp"
#include "resume.hpp"
#include "wipe.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

LOGOS_SDK_BEGIN

// Callback invoked when an exception is caught on an SDK thread so the instance can fire
// `report_failure` once (Q4(a), Fable P6/S4).
using PanicReportFn = void (*)(void* ctx, std::string_view method) noexcept;

// --- Thread-local execution context guards (§3.3, §3.5, IF l.1480, l.1934-1940, l.2043) ----------

namespace detail {

inline thread_local bool g_on_module_thread = false;
inline thread_local bool g_non_blocking_thread = false;

struct ModuleThreadFlagGuard {
    bool prev;
    ModuleThreadFlagGuard() noexcept : prev(g_on_module_thread) { g_on_module_thread = true; }
    ~ModuleThreadFlagGuard() { g_on_module_thread = prev; }
    ModuleThreadFlagGuard(const ModuleThreadFlagGuard&) = delete;
    ModuleThreadFlagGuard& operator=(const ModuleThreadFlagGuard&) = delete;
};

// [SPEC INTERFACE l.2043] This thread is in a prepared call's completion, up to the end of what its callback
// held. Nothing releases the call from here: not its own handle, not its route's release, not its route
// set's. Completions may nest; the chain is the thread's stack.
struct ActiveCompletionGuard {
    static inline thread_local const ActiveCompletionGuard* top = nullptr;
    const ActiveCompletionGuard* prev;
    std::uint64_t call_id;
    std::uint64_t route_id;  // of a Runtime Control call: 0
    ActiveCompletionGuard(std::uint64_t call, std::uint64_t route) noexcept
        : prev(top), call_id(call), route_id(route) {
        top = this;
    }
    ~ActiveCompletionGuard() { top = prev; }
    ActiveCompletionGuard(const ActiveCompletionGuard&) = delete;
    ActiveCompletionGuard& operator=(const ActiveCompletionGuard&) = delete;
};

// A handler or end callback of a route. They may nest, as completions.
struct ActiveRouteHandlerGuard {
    static inline thread_local const ActiveRouteHandlerGuard* top = nullptr;
    const ActiveRouteHandlerGuard* prev;
    std::uint64_t id;
    explicit ActiveRouteHandlerGuard(std::uint64_t route_id) noexcept : prev(top), id(route_id) { top = this; }
    ~ActiveRouteHandlerGuard() { top = prev; }
    ActiveRouteHandlerGuard(const ActiveRouteHandlerGuard&) = delete;
    ActiveRouteHandlerGuard& operator=(const ActiveRouteHandlerGuard&) = delete;
};

// A handler or the end callback of the subscription whose state is at `sub` (null: none). Not by its identifier:
// any value is one (INTERFACE l.1395), and a handler may begin before `subscribe` has given it.
struct ActiveSubHandlerGuard {
    static inline thread_local const ActiveSubHandlerGuard* top = nullptr;
    const ActiveSubHandlerGuard* prev;
    const void* sub;
    explicit ActiveSubHandlerGuard(const void* s) noexcept : prev(top), sub(s) { top = this; }
    ~ActiveSubHandlerGuard() { top = prev; }
    ActiveSubHandlerGuard(const ActiveSubHandlerGuard&) = delete;
    ActiveSubHandlerGuard& operator=(const ActiveSubHandlerGuard&) = delete;
};

// [SPEC INTERFACE l.1467-1468, l.1934-1939] This thread is inside an operation on a route's handle or one of
// its end callbacks, which may nest; the chain is the thread's stack. An operation on that handle from
// here is refused or handed off: the thread may hold the handle's operation lock.
struct OnHandleGuard {
    static inline thread_local const OnHandleGuard* top = nullptr;
    const OnHandleGuard* prev;
    std::uint64_t id;
    explicit OnHandleGuard(std::uint64_t route_id) noexcept : prev(top), id(route_id) { top = this; }
    ~OnHandleGuard() { top = prev; }
    OnHandleGuard(const OnHandleGuard&) = delete;
    OnHandleGuard& operator=(const OnHandleGuard&) = delete;
};

inline bool is_on_handle(std::uint64_t id) noexcept {
    if (id == 0) return false;
    for (const OnHandleGuard* g = OnHandleGuard::top; g != nullptr; g = g->prev) {
        if (g->id == id) return true;
    }
    return false;
}

inline bool is_in_completion_of(std::uint64_t call_id) noexcept {
    for (const ActiveCompletionGuard* g = ActiveCompletionGuard::top; g != nullptr; g = g->prev) {
        if (call_id != 0 && g->call_id == call_id) return true;
    }
    return false;
}

inline bool is_in_completion_on(std::uint64_t route_id) noexcept {
    for (const ActiveCompletionGuard* g = ActiveCompletionGuard::top; g != nullptr; g = g->prev) {
        if (route_id != 0 && g->route_id == route_id) return true;
    }
    return false;
}

inline bool is_in_route_handler(std::uint64_t id) noexcept {
    for (const ActiveRouteHandlerGuard* g = ActiveRouteHandlerGuard::top; g != nullptr; g = g->prev) {
        if (id != 0 && g->id == id) return true;
    }
    return id != 0 && is_on_handle(id);
}

inline bool is_in_sub_handler(const void* sub) noexcept {
    for (const ActiveSubHandlerGuard* g = ActiveSubHandlerGuard::top; g != nullptr; g = g->prev) {
        if (sub != nullptr && g->sub == sub) return true;
    }
    return false;
}

// [SPEC INTERFACE §2.5, IFC-0506] This thread is inside a callback belonging to the remote Runtime Control
// binding `remote_rc_id` (prepared call completion, subscription event handler, subscription end observer,
// or an in-flight vtable operation). Releasing that remote binding from here MUST be handed off to
// `handoff_exec`, never invoked inline.
struct ActiveRemoteRcCallbackGuard {
    static inline thread_local const ActiveRemoteRcCallbackGuard* top = nullptr;
    const ActiveRemoteRcCallbackGuard* prev;
    std::uint64_t id;
    explicit ActiveRemoteRcCallbackGuard(std::uint64_t remote_rc_id) noexcept : prev(top), id(remote_rc_id) {
        top = this;
    }
    ~ActiveRemoteRcCallbackGuard() { top = prev; }
    ActiveRemoteRcCallbackGuard(const ActiveRemoteRcCallbackGuard&) = delete;
    ActiveRemoteRcCallbackGuard& operator=(const ActiveRemoteRcCallbackGuard&) = delete;
};

inline bool is_in_remote_rc_callback(std::uint64_t id) noexcept {
    if (id == 0) return false;
    for (const ActiveRemoteRcCallbackGuard* g = ActiveRemoteRcCallbackGuard::top; g != nullptr; g = g->prev) {
        if (g->id == id) return true;
    }
    return false;
}

inline bool has_active_remote_rc_callback() noexcept {
    for (const ActiveRemoteRcCallbackGuard* g = ActiveRemoteRcCallbackGuard::top; g != nullptr; g = g->prev) {
        if (g->id != 0) return true;
    }
    return false;
}

// This thread is somewhere else where a release, a close or destroy may be waiting for it: in a use of the Runtime's
// bindings, an operation on a prepared call, a release up to the end of what it drops, a subscription's worker, a
// callback on the module thread, or any work of a service thread.
struct InOperation {
    static inline thread_local unsigned depth = 0;
    InOperation() noexcept { ++depth; }
    ~InOperation() { --depth; }
    InOperation(const InOperation&) = delete;
    InOperation& operator=(const InOperation&) = delete;
};

// [IMPL] Such a thread waits for no other thread's release, of whatever route, set or instance: what that release waits
// for may be making another one, which waits for this thread.
inline bool may_be_waited_for() noexcept {
    return ActiveCompletionGuard::top != nullptr || ActiveRouteHandlerGuard::top != nullptr ||
           OnHandleGuard::top != nullptr || has_active_remote_rc_callback() || InOperation::depth > 0;
}

}  // namespace detail

inline bool is_on_module_thread() noexcept { return detail::g_on_module_thread; }

// [S1-C5] Marks a thread (for example a GUI toolkit's main thread in `logos-qt-host`) on which
// synchronous Runtime Control and route calls must be refused with `NOT_READY` and `RouteLease`
// operations must stay non-blocking, even outside confined mode.
struct NonBlockingThreadGuard {
    bool prev;
    NonBlockingThreadGuard() noexcept : prev(detail::g_non_blocking_thread) { detail::g_non_blocking_thread = true; }
    ~NonBlockingThreadGuard() { detail::g_non_blocking_thread = prev; }
    NonBlockingThreadGuard(const NonBlockingThreadGuard&) = delete;
    NonBlockingThreadGuard& operator=(const NonBlockingThreadGuard&) = delete;
};

inline bool is_non_blocking_thread() noexcept { return detail::g_on_module_thread || detail::g_non_blocking_thread; }

namespace detail {

// Abstract base for `InstanceCore`'s per-binding Runtime Control subscription hub (`consumer.hpp`),
// keeping `provider.hpp` independent of `consumer.hpp`.
struct RcSubHubBase {
    virtual ~RcSubHubBase() = default;
    virtual void close() noexcept = 0;
};

}  // namespace detail

// --- Lazy per-instance Service Thread (Fable S8, S10) --------------------------------------------

class LazyServiceThread final : public Executor {
public:
    // Not `noexcept`, as the next two classes' and a lane's: an empty `std::deque` allocates in libstdc++.
    explicit LazyServiceThread(FailedState* failed = nullptr, PanicReportFn on_panic = nullptr,
                               void* panic_ctx = nullptr)
        : failed_(failed), on_panic_(on_panic), panic_ctx_(panic_ctx) {}
    LazyServiceThread(const LazyServiceThread&) = delete;
    LazyServiceThread& operator=(const LazyServiceThread&) = delete;
    ~LazyServiceThread() override { close(); }

    void set_panic_hook(FailedState* failed, PanicReportFn on_panic, void* panic_ctx) noexcept {
        std::lock_guard<std::mutex> lock(m_);
        failed_ = failed;
        on_panic_ = on_panic;
        panic_ctx_ = panic_ctx;
    }

    // Starts the thread on first need under the mutex. Returns false if closed or thread start fails.
    bool ensure_started() noexcept {
        std::unique_lock<std::mutex> lock(m_);
        if (closed_) return false;
        if (started_) return true;
#if LOGOS_SDK_EXCEPTIONS
        try {
            thread_ = std::thread([this] { run(); });
        } catch (...) {
            return false;
        }
#else
        thread_ = std::thread([this] { run(); });
#endif
        started_ = true;
        started_cv_.wait(lock, [this] { return thread_ready_; });
        return true;
    }

    bool post(Closure fn) noexcept override {
        if (!fn) return false;
        {
            std::unique_lock<std::mutex> lock(m_);
            if (closed_) return false;  // `fn` dropped on posting thread
            if (!started_) {
#if LOGOS_SDK_EXCEPTIONS
                try {
                    thread_ = std::thread([this] { run(); });
                } catch (...) {
                    return false;
                }
#else
                thread_ = std::thread([this] { run(); });
#endif
                started_ = true;
                started_cv_.wait(lock, [this] { return thread_ready_; });
            }
#if LOGOS_SDK_EXCEPTIONS
            try {
                q_.push_back(std::move(fn));
            } catch (...) {
                return false;
            }
#else
            q_.push_back(std::move(fn));
#endif
        }
        cv_.notify_one();
        return true;
    }

    bool runs_on_this_thread() const noexcept override {
        return thread_id_.load(std::memory_order_acquire) == std::this_thread::get_id();
    }

    bool was_started() const noexcept { return started_flag_.load(std::memory_order_acquire); }

    // [G335] As `ModuleThreadState::serve_until`.
    template <class Done>
    void serve_until(Done&& done) noexcept {
        LOGOS_SDK_REQUIRE(runs_on_this_thread(), "LazyServiceThread::serve_until() off its thread");
        while (step(done)) {
        }
    }

    void wake() noexcept {
        { std::lock_guard<std::mutex> lock(m_); }
        cv_.notify_all();
    }

    void close() noexcept {
        LOGOS_SDK_REQUIRE(!runs_on_this_thread(), "LazyServiceThread::close() called on its own thread");
        std::deque<Closure> dropped;
        bool join = false;
        {
            std::lock_guard<std::mutex> lock(m_);
            if (!closed_) {
                closed_ = true;
                join = started_;
            }
        }
        cv_.notify_all();
        if (join && thread_.joinable()) thread_.join();
        {
            std::lock_guard<std::mutex> lock(m_);
            dropped.swap(q_);
        }
    }

private:
    void run() noexcept {
        const detail::GuardedScope guarded;
        const detail::InOperation here;
        {
            std::lock_guard<std::mutex> lock(m_);
            thread_id_.store(std::this_thread::get_id(), std::memory_order_release);
            started_flag_.store(true, std::memory_order_release);
            thread_ready_ = true;
        }
        started_cv_.notify_all();
        while (step([] { return false; })) {
        }
    }

    // Runs the next closure; false once `done()`, or closed.
    template <class Done>
    bool step(Done&& done) noexcept {
        Closure fn;
        {
            std::unique_lock<std::mutex> lock(m_);
            bool over = false;
            cv_.wait(lock, [&] { return (over = closed_ || done()) || !q_.empty(); });
            if (over) return false;
            fn = std::move(q_.front());
            q_.pop_front();
        }
        if (!catch_all([&] { fn(); })) {
            if (failed_ != nullptr) {
                const detail::PanicText reason("service_thread");
                failed_->mark_failed(reason.view());
                detail::note_caught("service_thread");
                if (on_panic_ != nullptr) on_panic_(panic_ctx_, "service_thread");
            }
        }
        return true;
    }

    FailedState* failed_;
    PanicReportFn on_panic_;
    void* panic_ctx_;
    std::mutex m_;
    std::condition_variable cv_;
    std::condition_variable started_cv_;
    std::deque<Closure> q_;
    bool started_ = false;
    bool thread_ready_ = false;
    bool closed_ = false;
    std::thread thread_;
    std::atomic<std::thread::id> thread_id_{};
    std::atomic<bool> started_flag_{false};
};

// --- Confined Module Thread & Poster (G335, G440, G338/G613) -------------------------------------

class ModuleThreadState final : public Executor {
public:
    ModuleThreadState(FailedState* failed, PanicReportFn on_panic, void* panic_ctx)
        : failed_(failed), on_panic_(on_panic), panic_ctx_(panic_ctx) {}
    ModuleThreadState(const ModuleThreadState&) = delete;
    ModuleThreadState& operator=(const ModuleThreadState&) = delete;
    ~ModuleThreadState() override { close(); }

    bool start() noexcept {
        std::unique_lock<std::mutex> lock(m_);
        if (closed_) return false;
        if (started_) return true;
#if LOGOS_SDK_EXCEPTIONS
        try {
            thread_ = std::thread([this] { run(); });
        } catch (...) {
            return false;
        }
#else
        thread_ = std::thread([this] { run(); });
#endif
        started_ = true;
        started_cv_.wait(lock, [this] { return thread_ready_; });
        return true;
    }

    // Author / regular post: refused after destroy (drops closure on posting thread, G440).
    bool post(Closure fn) noexcept override {
        if (!fn) {
            posts_refused_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(m_);
            if (!started_ || closed_) {
                posts_refused_.fetch_add(1, std::memory_order_relaxed);
                return false;  // `fn` dropped here, on posting thread
            }
#if LOGOS_SDK_EXCEPTIONS
            try {
                q_.push_back(Item{std::move(fn), false});
            } catch (...) {
                posts_refused_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
#else
            q_.push_back(Item{std::move(fn), false});
#endif
        }
        cv_.notify_one();
        return true;
    }

    // System post (e.g., destroy step 2): runs even if the instance is failed, refused only after close.
    bool post_system(Closure fn) noexcept {
        if (!fn) return false;
        {
            std::lock_guard<std::mutex> lock(m_);
            if (!started_ || closed_) return false;
#if LOGOS_SDK_EXCEPTIONS
            try {
                q_.push_back(Item{std::move(fn), true});
            } catch (...) {
                return false;
            }
#else
            q_.push_back(Item{std::move(fn), true});
#endif
        }
        cv_.notify_one();
        return true;
    }

    // Runs `fn` on the module thread synchronously (inline if already on it). False when `fn` did not
    // run: the post was refused, or the queued closure was dropped, because the instance has failed
    // [G612] or the thread closed [G440]. The waiting call is answered either way.
    template <class F>
    bool call_sync(F&& fn, bool system = false) noexcept {
        if (runs_on_this_thread()) {
            catch_all([&] { fn(); });
            return true;
        }
        struct Sync {
            std::mutex mu;
            std::condition_variable cv;
            bool done = false;
            bool ran = false;
        } sync;
        // Held by the closure: it ends the wait when the closure is gone, run or dropped.
        struct Ticket {
            Sync* sync;
            bool ran = false;
            explicit Ticket(Sync* s) noexcept : sync(s) {}
            Ticket(Ticket&& o) noexcept : sync(std::exchange(o.sync, nullptr)), ran(o.ran) {}
            Ticket(const Ticket&) = delete;
            Ticket& operator=(const Ticket&) = delete;
            Ticket& operator=(Ticket&&) = delete;
            ~Ticket() {
                if (sync == nullptr) return;
                std::lock_guard<std::mutex> lock(sync->mu);
                sync->done = true;
                sync->ran = ran;
                sync->cv.notify_one();
            }
        };
        Closure task([&fn, ticket = Ticket(&sync)]() mutable {
            ticket.ran = true;
            catch_all([&] { fn(); });
        });
        const bool ok = system ? post_system(std::move(task)) : post(std::move(task));
        if (!ok) return false;
        std::unique_lock<std::mutex> lock(sync.mu);
        sync.cv.wait(lock, [&] { return sync.done; });
        return sync.ran;
    }

    bool runs_on_this_thread() const noexcept override {
        return thread_id_.load(std::memory_order_acquire) == std::this_thread::get_id();
    }

    std::uint64_t posts_refused() const noexcept { return posts_refused_.load(std::memory_order_relaxed); }

    // [G335; SPEC INTERFACE l.1928] For a call made on this thread that waits for work posted to it: runs
    // the queue, nested, until `done()` or the close. What makes `done()` true elsewhere then calls `wake`.
    template <class Done>
    void serve_until(Done&& done) noexcept {
        LOGOS_SDK_REQUIRE(runs_on_this_thread(), "ModuleThreadState::serve_until() off its thread");
        while (step(done)) {
        }
    }

    void wake() noexcept {
        { std::lock_guard<std::mutex> lock(m_); }
        cv_.notify_all();
    }

    // [G338, G613] Aborts if called from its own module thread; closes gate, joins, drops queued.
    void close() noexcept {
        LOGOS_SDK_REQUIRE(!runs_on_this_thread(), "destroy called on its own confined module thread");
        std::deque<Item> dropped;
        bool join = false;
        {
            std::lock_guard<std::mutex> lock(m_);
            if (!closed_) {
                closed_ = true;
                join = started_;
            }
        }
        cv_.notify_all();
        if (join && thread_.joinable()) thread_.join();
        {
            std::lock_guard<std::mutex> lock(m_);
            dropped.swap(q_);
        }
        // `dropped` closures are destroyed here, on the closing thread.
    }

private:
    struct Item {
        Closure fn;
        bool system = false;
    };

    void run() noexcept {
        const detail::GuardedScope guarded;
        const detail::ModuleThreadFlagGuard mt_guard;
        {
            std::lock_guard<std::mutex> lock(m_);
            thread_id_.store(std::this_thread::get_id(), std::memory_order_release);
            thread_ready_ = true;
        }
        started_cv_.notify_all();
        while (step([] { return false; })) {
        }
    }

    // Runs the next closure; false once `done()`, or closed.
    template <class Done>
    bool step(Done&& done) noexcept {
        Item item;
        {
            std::unique_lock<std::mutex> lock(m_);
            bool over = false;
            cv_.wait(lock, [&] { return (over = closed_ || done()) || !q_.empty(); });
            if (over) return false;
            item = std::move(q_.front());
            q_.pop_front();
        }
        if (!item.system && failed_ != nullptr && failed_->failed()) {
            // Failed instance runs no regular closures; `item` drops here on the module thread.
            return true;
        }
        if (!catch_all([&] { item.fn(); })) {
            if (!item.system && failed_ != nullptr) {
                const detail::PanicText reason("module_thread");
                failed_->mark_failed(reason.view());
                detail::note_caught("module_thread");
                if (on_panic_ != nullptr) on_panic_(panic_ctx_, "module_thread");
            }
        }
        return true;
    }

    FailedState* failed_;
    PanicReportFn on_panic_;
    void* panic_ctx_;
    std::mutex m_;
    std::condition_variable cv_;
    std::condition_variable started_cv_;
    std::deque<Item> q_;
    bool started_ = false;
    bool thread_ready_ = false;
    bool closed_ = false;
    std::thread thread_;
    std::atomic<std::thread::id> thread_id_{};
    std::atomic<std::uint64_t> posts_refused_{0};
};

// Copyable, thread-safe handle to post work onto a confined instance's module thread (G440).
class Poster {
public:
    Poster() noexcept = default;
    explicit Poster(std::shared_ptr<ModuleThreadState> state) noexcept : state_(std::move(state)) {}

    bool post(Closure fn) const noexcept {
        if (!state_) return false;
        return state_->post(std::move(fn));
    }

    template <class F>
        requires(!std::is_same_v<std::decay_t<F>, Closure> && std::is_invocable_r_v<void, std::decay_t<F>&>)
    bool post(F&& f) const noexcept {
        return post(Closure(std::forward<F>(f)));
    }

    bool runs_on_this_thread() const noexcept { return state_ && state_->runs_on_this_thread(); }
    std::uint64_t posts_refused() const noexcept { return state_ ? state_->posts_refused() : 0u; }
    explicit operator bool() const noexcept { return state_ != nullptr; }

private:
    std::shared_ptr<ModuleThreadState> state_;
};

// --- Confined Publisher Thread (G337: 64 events OR 1 MiB queued payload bytes) -------------------

inline constexpr std::size_t kPublisherMaxEvents = 64u;
inline constexpr std::size_t kPublisherMaxBytes = 1024u * 1024u;

class ConfinedPublisher {
public:
    ConfinedPublisher() = default;
    ConfinedPublisher(const ConfinedPublisher&) = delete;
    ConfinedPublisher& operator=(const ConfinedPublisher&) = delete;
    ~ConfinedPublisher() { drain_and_close(); }

    bool start(logos_publish_fn fn, void* user_data) noexcept {
        std::lock_guard<std::mutex> lock(m_);
        if (started_ || closed_) return started_ && !closed_;
        publish_fn_ = fn;
        user_data_ = user_data;
        if (publish_fn_ == nullptr) return true;  // module has no publish callback
#if LOGOS_SDK_EXCEPTIONS
        try {
            thread_ = std::thread([this] { run(); });
        } catch (...) {
            return false;
        }
#else
        thread_ = std::thread([this] { run(); });
#endif
        started_ = true;
        return true;
    }

    // [G337] Checks the 64-event / 1 MiB queue bounds and returns OK immediately on accept,
    // NOT_READY when full or closed. Optional `cell` receives the callback's actual result.
    Result<void> enqueue(std::string event_id, std::vector<std::uint8_t> data,
                         std::shared_ptr<CompletionCell<Result<void>>> cell = nullptr) noexcept {
        if (publish_fn_ == nullptr) {
            wipe(data);
            return unexpected(Failure(ErrorCode::NotReady, "this instance has no publish callback"));
        }
        if (data.empty()) {
            wipe(data);  // its capacity, as every refusal here
            return unexpected(module_error("an event payload is one CBOR map"));
        }
        {
            std::lock_guard<std::mutex> lock(m_);
            if (!started_ || closed_) {
                wipe(data);
                return unexpected(Failure(ErrorCode::NotReady, "publisher is closed"));
            }
            if (queued_events_ >= kPublisherMaxEvents || data.size() > kPublisherMaxBytes ||
                queued_bytes_ + data.size() > kPublisherMaxBytes) {
                wipe(data);
                return unexpected(Failure(ErrorCode::NotReady, "publish queue is full"));
            }
            const std::size_t n = data.size();
            Item item{std::move(event_id), std::move(data), std::move(cell)};
#if LOGOS_SDK_EXCEPTIONS
            try {
                q_.push_back(std::move(item));
            } catch (...) {
                // [G276] (A429-SC-09) The push leaves the item as it was (strong guarantee); its bytes go wiped.
                wipe(item.data);
                return unexpected(Failure(ErrorCode::Module, "out of memory for publish item"));
            }
#else
            q_.push_back(std::move(item));
#endif
            ++queued_events_;
            queued_bytes_ += n;
        }
        cv_.notify_one();
        return {};
    }

    // [destroy_order] Refuses new publishes, drains EVERY already-queued event, then joins.
    void drain_and_close() noexcept {
        bool join = false;
        {
            std::lock_guard<std::mutex> lock(m_);
            if (!closed_) {
                closed_ = true;
                join = started_;
            }
        }
        cv_.notify_all();
        if (join && thread_.joinable()) thread_.join();
    }

    std::uint64_t publish_refusals() const noexcept { return publish_refusals_.load(std::memory_order_relaxed); }
    std::uint32_t last_publish_refusal_code() const noexcept {
        return last_publish_refusal_code_.load(std::memory_order_relaxed);
    }

private:
    struct Item {
        std::string event_id;
        std::vector<std::uint8_t> data;
        std::shared_ptr<CompletionCell<Result<void>>> cell;
    };

    void run() noexcept {
        const detail::GuardedScope guarded;
        while (true) {
            Item item;
            {
                std::unique_lock<std::mutex> lock(m_);
                cv_.wait(lock, [this] { return closed_ || !q_.empty(); });
                if (q_.empty() && closed_) return;
                item = std::move(q_.front());
                q_.pop_front();
                --queued_events_;
                queued_bytes_ -= item.data.size();
            }
            logos_error_code_t rc = LOGOS_ERR_MODULE;
            catch_all([&] { rc = publish_fn_(user_data_, item.event_id.c_str(), item.data.data(), item.data.size()); });
            wipe(item.data);
            const int code = static_cast<int>(rc);
            Result<void> res;
            if (!is_allocated(code)) {
                publish_refusals_.fetch_add(1, std::memory_order_relaxed);
                last_publish_refusal_code_.store(static_cast<std::uint32_t>(LOGOS_ERR_MODULE),
                                                 std::memory_order_relaxed);
                res = unexpected(module_error("the publish callback returned an unallocated code"));
            } else if (code != LOGOS_OK) {
                publish_refusals_.fetch_add(1, std::memory_order_relaxed);
                last_publish_refusal_code_.store(static_cast<std::uint32_t>(code), std::memory_order_relaxed);
                res = unexpected(Failure(from_c(rc), "the publish callback refused " + item.event_id));
            }
            if (item.cell) item.cell->complete(std::move(res));
        }
    }

    logos_publish_fn publish_fn_ = nullptr;
    void* user_data_ = nullptr;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<Item> q_;
    std::size_t queued_events_ = 0;
    std::size_t queued_bytes_ = 0;
    bool started_ = false;
    bool closed_ = false;
    std::thread thread_;
    std::atomic<std::uint64_t> publish_refusals_{0};
    std::atomic<std::uint32_t> last_publish_refusal_code_{0};
};

// --- Release Set (Fable S7: one releaser per entry) & General PreparedCallEntry (S4/P6/S10) ------

// Sweep phases in `ReleaseSet::sweep_all()`: prepared calls are released BEFORE subscriptions,
// subscriptions BEFORE routes, and routes BEFORE remote Runtime Control bindings, guaranteeing
// safe teardown even for forgotten handles (IF l.2005, IFC-0503/0504). A route lease's helper thread is joined before
// all of them: it may still add a route (ROUTE-LEASE R8).
inline constexpr int kReleasePhaseHelper = -1;
inline constexpr int kReleasePhaseCall = 0;
inline constexpr int kReleasePhaseSubscription = 1;
inline constexpr int kReleasePhaseRoute = 2;
inline constexpr int kReleasePhaseRemoteRc = 3;

struct ReleaseEntry {
    virtual ~ReleaseEntry() = default;
    virtual void release_now() noexcept = 0;

    // What it belongs to: whoever waits for the release of that waits for this one too.
    struct Within {
        std::uint64_t route = 0;      // a call's; 0: none
        std::uint64_t route_set = 0;  // a call's or a route's
    };
    Within within;
};

class ReleaseSet : public std::enable_shared_from_this<ReleaseSet> {
public:
    // Routes and calls of every instance in the library count on: a thread's handler and completion checks
    // go by these alone, and a thread may be in callbacks of two instances.
    static std::uint64_t alloc_id() noexcept {
        static std::atomic<std::uint64_t> last{0};
        return last.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    std::uint64_t insert(std::shared_ptr<ReleaseEntry> entry, int phase = kReleasePhaseCall) {
        const std::uint64_t id = alloc_id();
        insert_with_id(id, std::move(entry), phase);
        return id;
    }

    void insert_with_id(std::uint64_t id, std::shared_ptr<ReleaseEntry> entry, int phase = kReleasePhaseCall) {
        std::lock_guard<std::mutex> lock(m_);
        entries_.emplace(id, Slot{phase, std::move(entry)});
        cv_.notify_all();  // a sweep that waits for another thread's release takes it
    }

    std::shared_ptr<ReleaseEntry> lookup(std::uint64_t id) const {
        std::lock_guard<std::mutex> lock(m_);
        auto it = entries_.find(id);
        return it == entries_.end() ? nullptr : it->second.entry;
    }

    // What a thread releases, from when it has taken it to when what the entry held is gone too. Releases may nest, and
    // a thread may be in several. One without an entry is a route set's close.
    class InProgress {
    public:
        InProgress(ReleaseSet& set, std::uint64_t id) noexcept
            : InProgress(set, id, ReleaseEntry::Within{}, std::unique_lock<std::mutex>(set.m_)) {}
        InProgress(ReleaseSet& set, std::uint64_t id, ReleaseEntry::Within within,
                   const std::unique_lock<std::mutex>&) noexcept
            : set_(set),
              keep_(set.weak_from_this().lock()),
              id_(id),
              within_(within),
              next_(std::exchange(set.in_progress_, this)) {}
        InProgress(const InProgress&) = delete;
        InProgress& operator=(const InProgress&) = delete;
        ~InProgress() {
            std::lock_guard<std::mutex> lock(set_.m_);
            InProgress** p = &set_.in_progress_;
            while (*p != this) p = &(*p)->next_;
            *p = next_;
            set_.cv_.notify_all();
        }

    private:
        friend class ReleaseSet;
        ReleaseSet& set_;
        std::shared_ptr<ReleaseSet> keep_;  // the release may let go of the set's last owner
        const std::uint64_t id_;
        const ReleaseEntry::Within within_;
        const std::thread::id thread_ = std::this_thread::get_id();
        InProgress* next_;
        const detail::InOperation here_;
    };

    // [Fable S7] Takes ownership of `id` under lock and releases it outside lock. False when it is gone.
    bool release_one(std::uint64_t id) noexcept {
        std::optional<InProgress> here;
        std::shared_ptr<ReleaseEntry> entry;
        {
            std::unique_lock<std::mutex> lock(m_);
            auto it = entries_.find(id);
            if (it == entries_.end()) return false;
            entry = std::move(it->second.entry);
            here.emplace(*this, id, entry ? entry->within : ReleaseEntry::Within{}, lock);
            entries_.erase(it);
        }
        if (entry) entry->release_now();
        return true;
    }

    // [SPEC INTERFACE l.1434, l.1483-1484, l.2041, l.2045] Whoever comes second to a release frees what the callbacks
    // use afterwards, as the first does. So it waits until what others release of `id`, and of what belongs to it, is
    // over. [IMPL] Not where a release may be waiting for this thread. Who waits here is in no release, so nothing that
    // is waited for here waits for it.
    // Gives what `test` answers then, before another release or close can begin, and true where this does not wait.
    // Lock order: this set's is held, then comes a route set's, then its list's. Nothing under those takes this one.
    template <class Test>
    bool wait_released(std::uint64_t id, const Test& test) noexcept {
        if (detail::may_be_waited_for()) return true;
        std::unique_lock<std::mutex> lock(m_);
        cv_.wait(lock, [&] {
            const InProgress* p = in_progress_;
            while (p != nullptr && p->id_ != id && p->within_.route != id && p->within_.route_set != id) p = p->next_;
            return p == nullptr;
        });
        return test();
    }

    void release_and_wait(std::uint64_t id) noexcept {
        release_one(id);
        (void)wait_released(id, [] { return true; });
    }

    // [SPEC INTERFACE l.2005] Destroy step 4 sweep: releases calls (phase 0), then subscriptions
    // (phase 1), then routes (phase 2), repeating until the set is empty and the releases that other threads
    // have taken are over (l.1957): a lane job left running (`DestroyPolicy::Detach`) may be inside one. Those of
    // this thread are frames below this one. It takes them one by one: a callback that the release of one waits for
    // may release another of them itself.
    void sweep_all() noexcept {
        while (true) {
            std::vector<std::uint64_t> batch;
            {
                std::unique_lock<std::mutex> lock(m_);
                cv_.wait(lock, [&] { return !entries_.empty() || !others_release(); });
                if (entries_.empty()) return;
                int min_phase = entries_.begin()->second.phase;
                for (const auto& kv : entries_) {
                    if (kv.second.phase < min_phase) min_phase = kv.second.phase;
                }
                for (const auto& kv : entries_) {
                    if (kv.second.phase == min_phase) batch.push_back(kv.first);
                }
            }
            for (const std::uint64_t id : batch) release_one(id);
        }
    }

    std::size_t size() const noexcept {
        std::lock_guard<std::mutex> lock(m_);
        return entries_.size();
    }

    // [ROUTE-LEASE R11, IMPL] The releases of remote bindings that go on in the background: `connect_remote` waits for
    // them, or it would get the admission that they are about to give up. Not longer than `limit`: such a release may
    // run a callback that waits for the very thread that connects.
    void remote_release_began() noexcept {
        std::lock_guard<std::mutex> lock(m_);
        ++remote_releases_;
    }
    void remote_release_over() noexcept {
        std::lock_guard<std::mutex> lock(m_);
        --remote_releases_;
        cv_.notify_all();
    }
    void wait_remote_releases(std::chrono::milliseconds limit) noexcept {
        if (detail::may_be_waited_for()) return;
        std::unique_lock<std::mutex> lock(m_);
        (void)cv_.wait_for(lock, limit, [this] { return remote_releases_ == 0; });
    }

private:
    struct Slot {
        int phase = kReleasePhaseCall;
        std::shared_ptr<ReleaseEntry> entry;
    };

    bool others_release() const noexcept {  // under `m_`
        const InProgress* p = in_progress_;
        while (p != nullptr && p->thread_ == std::this_thread::get_id()) p = p->next_;
        return p != nullptr;
    }

    mutable std::mutex m_;
    std::condition_variable cv_;
    InProgress* in_progress_ = nullptr;
    std::size_t remote_releases_ = 0;
    std::unordered_map<std::uint64_t, Slot> entries_;
};

// General prepared async call entry shared by `PreparedCall`, `AsyncCall`, and `report_failure`
// (Fable S4, S7; §3.5 Cases 1-4; IF l.2005, l.2039, l.2043).
struct PreparedCallEntry final : ReleaseEntry {
    logos_async_call_t call{};
    std::shared_ptr<void> keepalive;
    std::mutex op_mu;
    std::condition_variable op_cv;
    std::size_t in_op = 0;
    bool releasing = false;
    bool submitted = false;
    bool cancelled = false;
    bool released = false;

    bool is_stopping() noexcept {
        std::lock_guard<std::mutex> lock(op_mu);
        return releasing || cancelled || released;
    }

    void enter_op() noexcept {
        std::lock_guard<std::mutex> lock(op_mu);
        ++in_op;
    }

    void leave_op() noexcept {
        std::lock_guard<std::mutex> lock(op_mu);
        --in_op;
        op_cv.notify_all();
    }

    Result<void> submit_now() noexcept {
        {
            std::lock_guard<std::mutex> lock(op_mu);
            if (releasing || released) {
                return unexpected(Failure(ErrorCode::NotReady, "async call already released"));
            }
            if (submitted) {
                return unexpected(Failure(ErrorCode::Module, "async call already submitted"));
            }
            submitted = true;
            ++in_op;
        }
        const detail::InOperation here;
        if (call.vtable != nullptr && call.vtable->submit != nullptr) {
            catch_all([&] { call.vtable->submit(&call); });
        }
        leave_op();
        return {};
    }

    void cancel_now() noexcept {
        {
            std::lock_guard<std::mutex> lock(op_mu);
            if (releasing || released || cancelled) return;
            cancelled = true;
            ++in_op;
        }
        const detail::InOperation here;
        if (call.vtable != nullptr && call.vtable->cancel != nullptr) {
            catch_all([&] { call.vtable->cancel(&call); });
        }
        leave_op();
    }

    // The use of the entry by the preparation of its call, to the end of a scope: also of one that throws, which
    // a release would wait for without end. Unless `prepared`, the binding gave no call to release.
    class Preparing {
    public:
        explicit Preparing(PreparedCallEntry& e) noexcept : e_(e) { e_.enter_op(); }
        Preparing(const Preparing&) = delete;
        Preparing& operator=(const Preparing&) = delete;
        ~Preparing() {
            if (!prepared_) e_.call = logos_async_call_t{};
            e_.leave_op();
        }
        void prepared() noexcept { prepared_ = true; }

    private:
        PreparedCallEntry& e_;
        bool prepared_ = false;
    };

    // [SPEC INTERFACE l.2039] Waits for any active `submit` or `cancel` before calling `release`,
    // then drops `keepalive` only after `release` returns (guaranteeing `user_data` stays valid
    // through any in-flight completion callback).
    void release_now() noexcept override {
        {
            std::unique_lock<std::mutex> lock(op_mu);
            releasing = true;
            op_cv.wait(lock, [this] { return in_op == 0; });
            if (released) return;
            released = true;
        }
        if (call.vtable != nullptr && call.vtable->release != nullptr) {
            catch_all([&] { call.vtable->release(&call); });
        }
        call = logos_async_call_t{};
        keepalive.reset();
    }
};

namespace detail {

struct ReportFailureBox {
    std::shared_ptr<ReleaseSet> set;
    Executor* handoff = nullptr;
    std::uint64_t id = 0;

    // [SPEC INTERFACE l.2043] Completion callback NEVER calls `release`; clears the response owner
    // and hands off release to the service thread. If refused (teardown), `id` stays in `set` for
    // destroy step 4's sweep (IF l.2005).
    static void on_complete(void* user_data, logos_result_t, const std::uint8_t*, std::size_t,
                            logos_response_owner_t owner) noexcept {
        logos_response_owner_clear(&owner);
        auto* box = static_cast<ReportFailureBox*>(user_data);
        if (box == nullptr) return;
        std::shared_ptr<ReleaseSet> s = box->set;
        Executor* ex = box->handoff;
        const std::uint64_t entry_id = box->id;
        if (ex != nullptr && s != nullptr) {
            (void)ex->post(Closure([s = std::move(s), entry_id] { s->release_one(entry_id); }));
        }
    }
};

}  // namespace detail

// Submits a prepared `report_failure` call on `rc` using the general `PreparedCallEntry` path
// without blocking for completion (Fable P6/S4).
inline void submit_prepared_report_failure(const logos_runtime_control_binding_t* rc, std::shared_ptr<ReleaseSet> set,
                                           LazyServiceThread* svc, std::string_view reason) noexcept {
    if (rc == nullptr || rc->vtable == nullptr || rc->vtable->prepare_call == nullptr || !set) return;
    catch_all([&] {
        std::vector<std::uint8_t> req;
        cbor::Writer w(req);
        if (!reason.empty()) {
            w.map(1);
            w.text("reason");
            w.text(reason);
        } else {
            w.map(0);
        }
        const std::uint64_t id = set->alloc_id();
        auto box = std::make_shared<detail::ReportFailureBox>();
        box->set = set;
        box->handoff = svc;
        box->id = id;

        auto entry = std::make_shared<PreparedCallEntry>();
        entry->keepalive = box;

        logos_async_options_t opts{};
        opts.abi_version = kAsyncCallAbiVersion;
        opts.struct_size = sizeof(opts);
        opts.has_timeout = false;
        opts.timeout_ms = 0;

        logos_async_callbacks_t cbs{};
        cbs.abi_version = kAsyncCallAbiVersion;
        cbs.struct_size = sizeof(cbs);
        cbs.complete = &detail::ReportFailureBox::on_complete;
        cbs.user_data = box.get();

        // Register BEFORE prepare_call/submit so `id` is already populated if completion fires inline.
        entry->enter_op();
        set->insert_with_id(id, entry, kReleasePhaseCall);
        const logos_result_t pr =
            rc->vtable->prepare_call(rc, "report_failure", req.data(), req.size(), &opts, &cbs, &entry->call);
        if (pr.code != LOGOS_OK || entry->call.vtable == nullptr || entry->call.state == nullptr ||
            entry->call.vtable->abi_version != kAsyncCallAbiVersion ||
            entry->call.vtable->struct_size <
                offsetof(logos_async_call_vtable_t, release) + sizeof(entry->call.vtable->release) ||
            entry->call.vtable->submit == nullptr || entry->call.vtable->release == nullptr) {
            entry->call = logos_async_call_t{};
            entry->leave_op();
            set->release_one(id);
            return;
        }
        entry->leave_op();
        (void)entry->submit_now();
    });
}

// [Fable S10] Defers a prepared `report_failure` onto the service thread when caught inside a
// Runtime Control end callback (where invoking `prepare_call` on the reporting binding is forbidden).
inline void submit_prepared_report_failure_deferred(const logos_runtime_control_binding_t* rc,
                                                    std::shared_ptr<ReleaseSet> set, LazyServiceThread* svc,
                                                    std::string_view reason) noexcept {
    if (svc == nullptr) return;
    std::string copy;
    catch_all([&] { copy.assign(reason); });
    if (!svc->post(Closure([rc, set = std::move(set), svc, r = std::move(copy)] {
            submit_prepared_report_failure(rc, set, svc, r);
        }))) {
        std::fprintf(stderr, "logos-sdk-cpp: deferred report_failure could not start service thread\n");
    }
}

// --- Blocking Lanes (Fable R4, R5, P9, P12) ------------------------------------------------------

enum class FullQueuePolicy : std::uint8_t {
    Wait,
    Refuse,
};

enum class DestroyPolicy : std::uint8_t {
    Join,
    Detach,
};

struct LaneConfig {
    std::string name = "default";
    std::size_t workers = 1;
    std::size_t queue_bound = 16;
    FullQueuePolicy full_policy = FullQueuePolicy::Wait;
    DestroyPolicy destroy_policy = DestroyPolicy::Join;
};

enum class LaneSubmitStatus : std::uint8_t {
    Accepted,
    Refused,
    Cancelled,
    Closed,
    Failed,
};

struct LaneJobBase {
    virtual ~LaneJobBase() = default;
    virtual std::string_view method() const noexcept = 0;
    virtual bool is_cancelled() const noexcept = 0;
    virtual void run() = 0;
    virtual void reject(ErrorCode code) noexcept = 0;
};

class Lane {
public:
    // `owner` holds what the three pointers point to. A worker keeps it while a job runs, so one that
    // outlives destroy (`DestroyPolicy::Detach`) uses nothing freed.
    Lane(LaneConfig cfg, FailedState* failed, PanicReportFn on_panic, void* panic_ctx,
         std::weak_ptr<void> owner = {})
        : state_(std::make_shared<State>(std::move(cfg), failed, on_panic, panic_ctx, std::move(owner))) {}
    Lane(const Lane&) = delete;
    Lane& operator=(const Lane&) = delete;
    ~Lane() { close(); }

    const LaneConfig& config() const noexcept { return state_->cfg; }
    const std::string& name() const noexcept { return state_->cfg.name; }
    std::uint64_t running_jobs() const noexcept { return state_->running_jobs.load(std::memory_order_relaxed); }

    bool start() noexcept { return state_->start(); }
    LaneSubmitStatus submit(std::shared_ptr<LaneJobBase> job) noexcept { return state_->submit(std::move(job)); }
    void sweep_cancelled() noexcept { state_->sweep_cancelled(); }
    void drain_failed() noexcept { state_->drain_failed(); }
    void close() noexcept { state_->close(); }

private:
    struct State : std::enable_shared_from_this<State> {
        State(LaneConfig c, FailedState* f, PanicReportFn p, void* pc, std::weak_ptr<void> o)
            : cfg(std::move(c)), owner(std::move(o)), failed(f), on_panic(p), panic_ctx(pc) {
            if (cfg.workers == 0) cfg.workers = 1;
            if (cfg.queue_bound == 0) cfg.queue_bound = 1;
        }

        // False when a worker cannot start: the ones that did have then ended, and the lane stays closed.
        bool start() noexcept {
            std::vector<std::thread> idle;
            {
                std::lock_guard<std::mutex> lock(m);
                if (started || closed) return started && !closed;
                auto self = shared_from_this();
                if (catch_all([&] {
                        for (std::size_t i = 0; i < cfg.workers; ++i)
                            workers.emplace_back([self] { self->worker_loop(); });
                    })) {
                    started = true;
                    return true;
                }
                closed = true;
                idle.swap(workers);
            }
            work_cv.notify_all();
            for (auto& t : idle) t.join();
            return false;
        }

        LaneSubmitStatus submit(std::shared_ptr<LaneJobBase> job) noexcept {
            if (!job) return LaneSubmitStatus::Failed;
            {
                std::unique_lock<std::mutex> lock(m);
                if (failed != nullptr && failed->failed()) return LaneSubmitStatus::Failed;
                if (!started || closed) return LaneSubmitStatus::Closed;
                if (job->is_cancelled()) return LaneSubmitStatus::Cancelled;
                if (q.size() >= cfg.queue_bound) {
                    if (cfg.full_policy == FullQueuePolicy::Refuse) return LaneSubmitStatus::Refused;
                    // [Fable P9] FullQueuePolicy::Wait: submitting thread blocks until room, close, fail, or cancel.
                    space_cv.wait(lock, [&] {
                        return q.size() < cfg.queue_bound || closed || (failed != nullptr && failed->failed()) ||
                               job->is_cancelled();
                    });
                    if (failed != nullptr && failed->failed()) return LaneSubmitStatus::Failed;
                    if (closed) return LaneSubmitStatus::Closed;
                    if (job->is_cancelled()) return LaneSubmitStatus::Cancelled;
                }
#if LOGOS_SDK_EXCEPTIONS
                try {
                    q.push_back(std::move(job));
                } catch (...) {
                    return LaneSubmitStatus::Failed;
                }
#else
                q.push_back(std::move(job));
#endif
            }
            work_cv.notify_one();
            return LaneSubmitStatus::Accepted;
        }

        void sweep_cancelled() noexcept {
            std::vector<std::shared_ptr<LaneJobBase>> cancelled;
            {
                std::lock_guard<std::mutex> lock(m);
                std::deque<std::shared_ptr<LaneJobBase>> kept;
                while (!q.empty()) {
                    auto j = std::move(q.front());
                    q.pop_front();
                    if (j && j->is_cancelled()) {
                        cancelled.push_back(std::move(j));
                    } else {
                        kept.push_back(std::move(j));
                    }
                }
                q.swap(kept);
            }
            space_cv.notify_all();
            for (auto& j : cancelled) j->reject(ErrorCode::Cancelled);
        }

        void drain_failed() noexcept {
            std::deque<std::shared_ptr<LaneJobBase>> dropped;
            {
                std::lock_guard<std::mutex> lock(m);
                dropped.swap(q);
            }
            space_cv.notify_all();
            work_cv.notify_all();
            for (auto& j : dropped) {
                if (j) j->reject(ErrorCode::Module);
            }
        }

        void close() noexcept {
            std::deque<std::shared_ptr<LaneJobBase>> dropped;
            std::vector<std::thread> to_finish;
            {
                std::lock_guard<std::mutex> lock(m);
                if (closed) return;
                closed = true;
                if (cfg.destroy_policy == DestroyPolicy::Detach) {
                    detached.store(true, std::memory_order_release);
                    failed = nullptr;
                    on_panic = nullptr;
                    panic_ctx = nullptr;
                }
                dropped.swap(q);
                to_finish.swap(workers);
            }
            work_cv.notify_all();
            space_cv.notify_all();
            for (auto& j : dropped) {
                if (j) j->reject(ErrorCode::NotReady);
            }
            for (auto& t : to_finish) {
                if (!t.joinable()) continue;
                if (cfg.destroy_policy == DestroyPolicy::Join) {
                    t.join();
                } else {
                    t.detach();
                }
            }
        }

        void worker_loop() noexcept {
            const detail::GuardedScope guarded;
            while (true) {
                // Taken with the job, under the lock `close` takes: the owner is alive then, and the job
                // is gone before it. `close` clears the pointers, so the worker uses its own copies.
                std::shared_ptr<void> hold;
                FailedState* failing = nullptr;
                PanicReportFn report = nullptr;
                void* report_ctx = nullptr;
                std::shared_ptr<LaneJobBase> job;
                {
                    std::unique_lock<std::mutex> lock(m);
                    work_cv.wait(lock, [this] { return closed || !q.empty(); });
                    if (closed && q.empty()) return;
                    if (q.empty()) continue;
                    hold = owner.lock();
                    failing = failed;
                    report = on_panic;
                    report_ctx = panic_ctx;
                    job = std::move(q.front());
                    q.pop_front();
                }
                space_cv.notify_one();
                if (!job) continue;
                if (!detached.load(std::memory_order_acquire) && failing != nullptr && failing->failed()) {
                    job->reject(ErrorCode::Module);
                    continue;
                }
                if (job->is_cancelled()) {
                    job->reject(ErrorCode::Cancelled);
                    continue;
                }
                running_jobs.fetch_add(1, std::memory_order_relaxed);
                const bool ok = catch_all([&] { job->run(); });
                running_jobs.fetch_sub(1, std::memory_order_relaxed);
                if (!ok) {
                    if (!detached.load(std::memory_order_acquire) && failing != nullptr) {
                        const std::string_view meth = job->method();
                        const detail::PanicText reason(meth);
                        failing->mark_failed(reason.view());
                        detail::note_caught(meth);
                        if (report != nullptr) report(report_ctx, meth);
                    }
                    job->reject(ErrorCode::Module);
                    drain_failed();
                }
            }
        }

        LaneConfig cfg;
        std::weak_ptr<void> owner;
        FailedState* failed;  // with the next two, under `m`
        PanicReportFn on_panic;
        void* panic_ctx;
        std::atomic<bool> detached{false};
        std::mutex m;
        std::condition_variable work_cv;
        std::condition_variable space_cv;
        std::deque<std::shared_ptr<LaneJobBase>> q;
        std::vector<std::thread> workers;
        bool started = false;
        bool closed = false;
        std::atomic<std::uint64_t> running_jobs{0};
    };

    std::shared_ptr<State> state_;
};

LOGOS_SDK_END

#endif  // LOGOS_SDK_RUNTIME_HPP
