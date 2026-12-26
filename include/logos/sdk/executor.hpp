// logos/sdk/executor.hpp: where posted work runs (stepSDK-plan.md §3.3, §4.2).
//
// - `Closure`: a move-only `void()` callable. Making one never throws: an allocation failure gives an
//   empty closure, which `post` refuses.
// - `Executor`: what a completion posts to. A post that is refused (the executor is closed) drops the
//   closure where it was posted, on the posting thread (G440's gate), and returns false.
// - `SerialExecutor`: one thread, one queue, closures run one at a time in posting order. It is the
//   building block of the instance's service thread and module thread (C4 starts them; §3.3). Each
//   closure runs under the exception policy's catch (G611): one that throws fails the instance it was
//   given, if any, and the thread goes on. Once that instance has failed, later closures are dropped
//   on this thread without running (G612: a failed instance runs no handlers).
//   Closing refuses every later post, lets the closure that is running finish, drops what is still
//   queued (its destructors run on the closing thread, after the thread is joined), and joins.
//   Closing from the executor's own thread is a broken precondition (G613), as the kit's destroy on
//   its own module thread is.
#ifndef LOGOS_SDK_EXECUTOR_HPP
#define LOGOS_SDK_EXECUTOR_HPP

#include "config.hpp"
#include "guard.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>

LOGOS_SDK_BEGIN

class Closure {
public:
    Closure() noexcept = default;

    template <class F>
        requires(!std::is_same_v<std::decay_t<F>, Closure> && std::is_invocable_r_v<void, std::decay_t<F>&>)
    Closure(F&& f) noexcept(std::is_nothrow_constructible_v<std::decay_t<F>, F&&>)
        : p_(new (std::nothrow) Impl<std::decay_t<F>>(std::forward<F>(f))) {}

    Closure(Closure&&) noexcept = default;
    Closure& operator=(Closure&&) noexcept = default;
    Closure(const Closure&) = delete;
    Closure& operator=(const Closure&) = delete;

    explicit operator bool() const noexcept { return p_ != nullptr; }
    void operator()() { p_->call(); }

private:
    struct Base {
        virtual ~Base() = default;
        virtual void call() = 0;
    };
    template <class F>
    struct Impl final : Base {
        explicit Impl(F&& f) : f(std::move(f)) {}
        explicit Impl(const F& f) : f(f) {}
        void call() override { f(); }
        F f;
    };
    std::unique_ptr<Base> p_;
};

class Executor {
public:
    virtual ~Executor() = default;
    // Runs `fn` later, on the executor's thread; never inline. False, with `fn` dropped here, when
    // the executor refuses it.
    virtual bool post(Closure fn) noexcept = 0;
    // Whether the calling thread is the executor's own.
    virtual bool runs_on_this_thread() const noexcept = 0;
};

namespace detail {

// The thread that an executor runs on. The system may give a new thread the id of one that has ended, so the id is
// kept only while the executor's loop runs.
class OwnThread {
public:
    // Held by the loop, on its thread, around everything else there.
    class Here {
    public:
        explicit Here(OwnThread& own) noexcept : own_(own) {
            own_.id_.store(std::this_thread::get_id(), std::memory_order_release);
        }
        ~Here() { own_.id_.store(std::thread::id(), std::memory_order_release); }
        Here(const Here&) = delete;
        Here& operator=(const Here&) = delete;

    private:
        OwnThread& own_;
    };

    bool is_this_one() const noexcept {
        return id_.load(std::memory_order_acquire) == std::this_thread::get_id();
    }

private:
    std::atomic<std::thread::id> id_{};
};

}  // namespace detail

class SerialExecutor final : public Executor {
public:
    // `failed`, if given, is the instance a throwing closure fails.
    explicit SerialExecutor(FailedState* failed = nullptr) noexcept : failed_(failed) {}
    SerialExecutor(const SerialExecutor&) = delete;
    SerialExecutor& operator=(const SerialExecutor&) = delete;
    ~SerialExecutor() override { close(); }

    // Starts the thread. False if it cannot start (then every post is refused).
    bool start() noexcept {
        std::lock_guard<std::mutex> lock(m_);
        if (started_ || closed_) return started_ && !closed_;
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

    bool post(Closure fn) noexcept override {
        if (!fn) return false;
        {
            std::lock_guard<std::mutex> lock(m_);
            if (!started_ || closed_) return false;  // `fn` is dropped here, on the posting thread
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
        return own_thread_.is_this_one();
    }

    // Refuses later posts, joins the thread, then drops what was still queued. Idempotent.
    void close() noexcept {
        LOGOS_SDK_REQUIRE(!runs_on_this_thread(), "SerialExecutor::close() on its own thread");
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
        // `dropped` is destroyed here, on the closing thread.
    }

    // Closures taken from the queue so far, run or dropped by a failed instance (tests).
    std::size_t ran() const noexcept { return ran_.load(); }

private:
    void run() noexcept {
        const detail::OwnThread::Here on_own_thread(own_thread_);
        const detail::GuardedScope guarded;
        while (true) {
            Closure fn;
            {
                std::unique_lock<std::mutex> lock(m_);
                cv_.wait(lock, [this] { return closed_ || !q_.empty(); });
                if (closed_) return;
                fn = std::move(q_.front());
                q_.pop_front();
            }
            if (failed_ != nullptr) {
                guarded_void(*failed_, "a posted closure", [&] { fn(); });
            } else {
                catch_all([&] { fn(); });
            }
            ran_.fetch_add(1);
            // `fn` is dropped here, on this thread, before the next one runs.
        }
    }

    FailedState* failed_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<Closure> q_;
    bool started_ = false;
    bool closed_ = false;
    std::thread thread_;
    detail::OwnThread own_thread_;
    std::atomic<std::size_t> ran_{0};
};

LOGOS_SDK_END

#endif  // LOGOS_SDK_EXECUTOR_HPP
