// logos/sdk/resume.hpp: the posted resume (stepSDK-plan.md §4.2; Fable C1).
//
// In C++ a wake is a resume. If a completion callback resumed the coroutine in place, the coroutine
// would run on inside the callback, and when it ended its call's destructor would release from that
// callback, which IF l.2043 forbids and which deadlocks (release waits for the callback to return).
// So the completion stores the outcome and **posts** the resume: to the module thread in confined
// mode, to the instance's service thread in shared mode (§3.3). A coroutine is never resumed inside
// `complete`.
//
// `CompletionCell<T>` is the meeting point of one completion and one awaiting coroutine, of any
// coroutine type (§4.2: "every coroutine that awaits an SDK call, not only the SDK's own task type"):
// - `complete(outcome)` is called once, from any thread. It stores the outcome; if a coroutine is
//   suspended on the cell it posts that coroutine's resume and returns. It never runs the coroutine.
// - `co_await cell` takes the outcome. If it is already there, the coroutine goes on without
//   suspending, on its own thread, which is not the completion's. Otherwise it suspends until the
//   posted resume runs it on the executor.
// - If the executor refuses the post (it is closed: teardown, G440), the coroutine stays suspended and
//   `complete` returns false. Its frame is then destroyed by whoever owns it: for the SDK's task type,
//   destroy's step 4 (§3.3, Fable S9; C4).
// - The owner of a suspended frame may destroy it on the thread that would resume it, or once that one has
//   ended, if the cell is shared (`std::make_shared`), as those of the SDK's awaitables are: then nothing
//   resumes it, neither an outcome that comes later nor a resume that is posted already. Otherwise the two
//   race, and that race is the author's.
//
// After `complete` has posted a resume it touches the cell no more: the coroutine may run at once and
// destroy the cell.
#ifndef LOGOS_SDK_RESUME_HPP
#define LOGOS_SDK_RESUME_HPP

#include "config.hpp"
#include "executor.hpp"

#include <atomic>
#include <coroutine>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

LOGOS_SDK_BEGIN

template <class T>
class CompletionCell : public std::enable_shared_from_this<CompletionCell<T>> {
public:
    explicit CompletionCell(Executor& executor) noexcept : executor_(&executor) {}
    CompletionCell(const CompletionCell&) = delete;
    CompletionCell& operator=(const CompletionCell&) = delete;

    // Stores the outcome; posts the waiting coroutine's resume, if one waits. Called once. False only
    // when a resume was due and the executor refused it.
    bool complete(T outcome) noexcept {
        LOGOS_SDK_REQUIRE(!completed_.exchange(true, std::memory_order_relaxed), "CompletionCell completed twice");
        outcome_.emplace(std::move(outcome));
        const int prev = state_.exchange(kDone, std::memory_order_acq_rel);
        if (prev != kWaiting) return true;
        // A coroutine is suspended here and nothing else resumes it, so the cell is still alive.
        const std::coroutine_handle<> h = waiter_;
        Executor* ex = executor_;
        // The resume holds the cell, if it is shared: the frame may be destroyed before it runs (`abandon`).
        if (ex->post(Closure([h, self = this->weak_from_this().lock()] {
                if (!self || !self->abandoned_.load(std::memory_order_acquire)) h.resume();
            }))) {
            return true;  // the cell may be gone from here on
        }
        refused_.store(true, std::memory_order_release);
        return false;
    }

    // The frame that waits here is being destroyed, on the thread that would resume it: an outcome that comes from now
    // on resumes nothing, nor does a resume that is posted already.
    void abandon() noexcept {
        abandoned_.store(true, std::memory_order_release);
        int expected = kWaiting;
        if (!state_.compare_exchange_strong(expected, kEmpty, std::memory_order_acq_rel) && expected == kDone) {
            outcome_.reset();  // a marked one is wiped here, not when that resume goes
        }
    }

    bool ready() const noexcept { return state_.load(std::memory_order_acquire) == kDone; }
    bool awaited() const noexcept { return awaited_.load(std::memory_order_relaxed); }
    bool refused() const noexcept { return refused_.load(std::memory_order_acquire); }

    // Held by the frame that awaits the cell. Destroyed while that one is suspended, it abandons a shared cell.
    class Awaiter {
    public:
        explicit Awaiter(CompletionCell* cell) noexcept : cell_(cell), shared_(cell->weak_from_this().lock()) {}
        Awaiter(Awaiter&& o) noexcept
            : cell_(o.cell_), shared_(std::move(o.shared_)), suspended_(std::exchange(o.suspended_, false)) {}
        Awaiter& operator=(Awaiter&&) = delete;
        ~Awaiter() {
            if (suspended_ && shared_) shared_->abandon();
        }

        bool await_ready() const noexcept { return cell_->ready(); }

        // Suspends unless the outcome arrived in the meantime; then the coroutine goes on here.
        bool await_suspend(std::coroutine_handle<> h) noexcept {
            cell_->waiter_ = h;
            suspended_ = true;  // before the exchange: after it the coroutine may run on elsewhere
            int expected = kEmpty;
            if (cell_->state_.compare_exchange_strong(expected, kWaiting, std::memory_order_acq_rel,
                                                      std::memory_order_acquire)) {
                return true;
            }
            suspended_ = false;
            return false;
        }

        T await_resume() noexcept(std::is_nothrow_move_constructible_v<T>) {
            suspended_ = false;
            return std::move(*cell_->outcome_);
        }

    private:
        CompletionCell* cell_;
        std::shared_ptr<CompletionCell> shared_;  // null where the cell is not
        bool suspended_ = false;
    };

    Awaiter operator co_await() & noexcept {
        LOGOS_SDK_REQUIRE(!awaited_.exchange(true, std::memory_order_relaxed), "CompletionCell awaited twice");
        return Awaiter(this);
    }

private:
    static constexpr int kEmpty = 0, kWaiting = 1, kDone = 2;

    Executor* executor_;
    std::atomic<int> state_{kEmpty};
    std::atomic<bool> completed_{false};
    std::atomic<bool> awaited_{false};
    std::atomic<bool> refused_{false};
    std::atomic<bool> abandoned_{false};
    std::coroutine_handle<> waiter_{};
    std::optional<T> outcome_;
};

LOGOS_SDK_END

#endif  // LOGOS_SDK_RESUME_HPP
