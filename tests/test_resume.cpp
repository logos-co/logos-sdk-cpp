// The serial executor and the posted resume (stepSDK-plan.md §3.3, §4.2; Fable C1): closures run in
// order on the executor's thread, refused posts drop the closure where it was posted, closing drops
// what is queued on the closing thread; a completion never resumes its coroutine inline, an outcome
// already there is taken without suspending, a refused resume leaves the frame for its owner, and the
// race between completing and awaiting never runs the coroutine on the completing thread.
#include <logos/sdk/failure.hpp>
#include <logos/sdk/executor.hpp>
#include <logos/sdk/resume.hpp>

#include "check.hpp"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sdk = logos::sdk;

namespace {

// Closures queue until the test runs them: the resume is observable as posted, not run.
struct ManualExecutor final : sdk::Executor {
    std::mutex m;
    std::vector<sdk::Closure> q;
    bool closed = false;
    std::thread::id owner = std::this_thread::get_id();

    bool post(sdk::Closure fn) noexcept override {
        std::lock_guard<std::mutex> lock(m);
        if (closed || !fn) return false;
        q.push_back(std::move(fn));
        return true;
    }
    bool runs_on_this_thread() const noexcept override { return std::this_thread::get_id() == owner; }
    std::size_t queued() {
        std::lock_guard<std::mutex> lock(m);
        return q.size();
    }
    void run_all() {
        std::vector<sdk::Closure> v;
        {
            std::lock_guard<std::mutex> lock(m);
            v.swap(q);
        }
        for (auto& f : v) f();
    }
};

// A coroutine whose frame its owner destroys.
struct Task {
    struct promise_type {
        Task get_return_object() noexcept { return Task{std::coroutine_handle<promise_type>::from_promise(*this)}; }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::abort(); }
    };
    explicit Task(std::coroutine_handle<promise_type> h) noexcept : h(h) {}
    Task(Task&& o) noexcept : h(std::exchange(o.h, {})) {}
    Task(const Task&) = delete;
    ~Task() {
        if (h) h.destroy();
    }
    bool done() const noexcept { return h.done(); }
    std::coroutine_handle<promise_type> h;
};

// A coroutine that starts lazily (so the ramp function returns before the frame can be resumed
// and destroyed on another thread) and destroys its own frame when it ends.
struct Detached {
    struct promise_type {
        Detached get_return_object() noexcept {
            return Detached{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::abort(); }
    };
    std::coroutine_handle<promise_type> h;
    void start() noexcept {
        if (h) std::exchange(h, {}).resume();
    }
};

struct Seen {
    std::atomic<bool> resumed{false};
    std::thread::id thread;
    int value = 0;
};

struct Tracker {
    std::atomic<int>* destroyed;
    std::thread::id* where;
    std::atomic<bool> live{true};
    Tracker(std::atomic<int>* d, std::thread::id* w) : destroyed(d), where(w) {}
    ~Tracker() {
        if (where != nullptr) *where = std::this_thread::get_id();
        destroyed->fetch_add(1);
    }
};

Task await_int(sdk::CompletionCell<int>& cell, Seen& seen) {
    const int v = co_await cell;
    seen.value = v;
    seen.thread = std::this_thread::get_id();
    seen.resumed.store(true);
}

struct FrameLocal {
    std::atomic<int>* destroyed;
    ~FrameLocal() { destroyed->fetch_add(1); }
};

Task await_and_track(sdk::CompletionCell<int>& cell, std::atomic<int>& destroyed, Seen& seen) {
    FrameLocal local{&destroyed};
    seen.value = co_await cell;
    seen.resumed.store(true);
}

void wait_until(const std::atomic<bool>& flag) {
    for (int i = 0; i < 200000 && !flag.load(); ++i) std::this_thread::sleep_for(std::chrono::microseconds(50));
}

}  // namespace

TEST(closures_run_in_order_on_the_executor_thread) {
    sdk::SerialExecutor ex;
    CHECK(!ex.post(sdk::Closure([] {})));  // not started
    CHECK(ex.start());
    CHECK(ex.start());
    std::mutex m;
    std::vector<int> order;
    std::atomic<bool> on_own{true};
    std::atomic<bool> done{false};
    for (int i = 0; i < 100; ++i)
        CHECK(ex.post(sdk::Closure([&, i] {
            if (!ex.runs_on_this_thread()) on_own.store(false);
            std::lock_guard<std::mutex> lock(m);
            order.push_back(i);
            if (i == 99) done.store(true);
        })));
    wait_until(done);
    CHECK(!ex.runs_on_this_thread());
    ex.close();
    CHECK(on_own.load());
    CHECK_EQ(order.size(), std::size_t{100});
    bool in_order = true;
    for (int i = 0; i < 100 && i < static_cast<int>(order.size()); ++i) in_order = in_order && order[static_cast<std::size_t>(i)] == i;
    CHECK(in_order);
    CHECK_EQ(ex.ran(), std::size_t{100});
    ex.close();  // idempotent
    CHECK(!ex.post(sdk::Closure([] {})));
}

TEST(a_refused_post_drops_the_closure_on_the_posting_thread) {
    sdk::SerialExecutor ex;
    CHECK(ex.start());
    ex.close();
    std::atomic<int> destroyed{0};
    std::thread::id where;
    {
        auto t = std::make_shared<Tracker>(&destroyed, &where);
        CHECK(!ex.post(sdk::Closure([t] { t->live.store(false); })));
    }
    CHECK_EQ(destroyed.load(), 1);
    CHECK(where == std::this_thread::get_id());
}

TEST(close_drops_what_is_queued_on_the_closing_thread) {
    sdk::SerialExecutor ex;
    CHECK(ex.start());
    std::atomic<bool> go{false};
    std::atomic<bool> first_running{false};
    CHECK(ex.post(sdk::Closure([&] {
        first_running.store(true);
        wait_until(go);
    })));
    wait_until(first_running);
    std::atomic<int> destroyed{0};
    std::atomic<int> ran{0};
    std::thread::id where[3];
    for (auto& w : where) {
        auto t = std::make_shared<Tracker>(&destroyed, &w);
        CHECK(ex.post(sdk::Closure([t, &ran] { ran.fetch_add(1); })));
    }
    std::thread::id closer_id;
    std::thread closer([&] {
        closer_id = std::this_thread::get_id();
        ex.close();
    });
    // Once closed, posts are refused; then the running closure may finish.
    for (int i = 0; i < 200000; ++i) {
        if (!ex.post(sdk::Closure([] {}))) break;
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    go.store(true);
    closer.join();
    CHECK_EQ(ran.load(), 0);
    CHECK_EQ(destroyed.load(), 3);
    for (const auto& w : where) CHECK(w == closer_id);
}

#if LOGOS_SDK_EXCEPTIONS
TEST(a_throwing_closure_fails_the_instance_and_the_thread_goes_on) {
    sdk::FailedState failed;
    sdk::SerialExecutor ex(&failed);
    CHECK(ex.start());
    std::atomic<bool> after{false};
    CHECK(ex.post(sdk::Closure([] { throw 7; })));
    CHECK(ex.post(sdk::Closure([&] { after.store(true); })));
    for (int i = 0; i < 200000 && ex.ran() < 2; ++i) std::this_thread::sleep_for(std::chrono::microseconds(50));
    CHECK_EQ(ex.ran(), std::size_t{2});
    // The thread went on, and the failed instance's later closure was dropped without running (G612).
    CHECK(ex.post(sdk::Closure([] {})));
    ex.close();
    CHECK(failed.failed() && failed.take_report());
    CHECK(!after.load());
}
#endif

TEST(a_completion_posts_the_resume_and_never_runs_it) {
    ManualExecutor ex;
    sdk::CompletionCell<int> cell(ex);
    Seen seen;
    Task t = await_int(cell, seen);
    CHECK(!seen.resumed.load());
    CHECK(!cell.ready());
    CHECK(cell.complete(5));
    CHECK(!seen.resumed.load());  // not inline
    CHECK_EQ(ex.queued(), std::size_t{1});
    ex.run_all();
    CHECK(seen.resumed.load());
    CHECK_EQ(seen.value, 5);
    CHECK(t.done());
}

TEST(an_outcome_already_there_is_taken_without_suspending) {
    ManualExecutor ex;
    sdk::CompletionCell<int> cell(ex);
    CHECK(cell.complete(9));
    CHECK(cell.ready());
    CHECK_EQ(ex.queued(), std::size_t{0});
    Seen seen;
    Task t = await_int(cell, seen);
    CHECK(seen.resumed.load());
    CHECK_EQ(seen.value, 9);
    CHECK(seen.thread == std::this_thread::get_id());
    CHECK(t.done());
    CHECK_EQ(ex.queued(), std::size_t{0});
}

TEST(a_refused_resume_leaves_the_frame_to_its_owner) {
    ManualExecutor ex;
    sdk::CompletionCell<int> cell(ex);
    std::atomic<int> destroyed{0};
    Seen seen;
    {
        Task t = await_and_track(cell, destroyed, seen);
        ex.closed = true;  // teardown: the executor refuses
        CHECK(!cell.complete(1));
        CHECK(cell.refused());
        CHECK(!seen.resumed.load());
        CHECK(!t.done());
        CHECK_EQ(destroyed.load(), 0);
    }
    // The owner destroyed the suspended frame; its locals' destructors ran, the body did not go on.
    CHECK_EQ(destroyed.load(), 1);
    CHECK(!seen.resumed.load());
}

TEST(results_carry_failures_through_the_cell) {
    ManualExecutor ex;
    sdk::CompletionCell<sdk::Result<std::string>> cell(ex);
    CHECK(cell.complete(sdk::unexpected(sdk::Failure(sdk::ErrorCode::Timeout, "late"))));
    struct Out {
        bool ok = true;
        sdk::ErrorCode code = sdk::ErrorCode::Ok;
    } out;
    auto co = [](sdk::CompletionCell<sdk::Result<std::string>>& c, Out& o) -> Task {
        sdk::Result<std::string> r = co_await c;
        o.ok = r.has_value();
        if (!r) o.code = r.error().code;
    };
    Task t = co(cell, out);
    CHECK(!out.ok && out.code == sdk::ErrorCode::Timeout);
}

namespace {

std::atomic<sdk::CompletionCell<int>*> g_cell{nullptr};
std::atomic<int> g_finished{0};
std::atomic<int> g_on_completer{0};
std::atomic<int> g_on_executor{0};
std::atomic<int> g_on_own{0};
std::atomic<std::thread::id> g_completer{};
sdk::SerialExecutor* g_ex = nullptr;

// The cell lives in the frame, which ends (and is destroyed) as soon as the coroutine finishes: a
// completion that touched the cell after posting would touch freed memory.
Detached racer(int expect) {
    sdk::CompletionCell<int> cell(*g_ex);
    const std::thread::id own = std::this_thread::get_id();
    g_cell.store(&cell);
    // Now and then a pause, so the completion sometimes lands before the coroutine suspends.
    for (int k = 0; k < expect % 4; ++k) std::this_thread::yield();
    const int v = co_await cell;
    const std::thread::id now = std::this_thread::get_id();
    if (now == g_completer.load()) g_on_completer.fetch_add(1);
    else if (g_ex->runs_on_this_thread()) g_on_executor.fetch_add(1);
    else if (now == own) g_on_own.fetch_add(1);
    if (v == expect) g_finished.fetch_add(1);
}

}  // namespace

TEST(completing_and_awaiting_race) {
    sdk::SerialExecutor ex;
    CHECK(ex.start());
    g_ex = &ex;
    constexpr int kRounds = 2000;
    std::atomic<bool> stop{false};
    std::thread completer([&] {
        g_completer.store(std::this_thread::get_id());
        int n = 0;
        while (n < kRounds) {
            sdk::CompletionCell<int>* c = g_cell.exchange(nullptr);
            if (c == nullptr) {
                if (stop.load()) break;
                std::this_thread::yield();
                continue;
            }
            c->complete(n);
            ++n;
        }
    });
    while (g_completer.load() == std::thread::id{}) std::this_thread::yield();
    for (int i = 0; i < kRounds; ++i) {
        const int before = g_finished.load();
        racer(i).start();
        // One round at a time: the next racer waits until this one has finished.
        for (int k = 0; k < 2000000 && g_finished.load() == before; ++k) std::this_thread::yield();
    }
    stop.store(true);
    completer.join();
    ex.close();
    g_ex = nullptr;
    CHECK_EQ(g_finished.load(), kRounds);
    CHECK_EQ(g_on_completer.load(), 0);
    CHECK_EQ(g_on_executor.load() + g_on_own.load(), kRounds);
    std::printf("     race: %d resumed on the executor, %d went on without suspending\n", g_on_executor.load(),
                g_on_own.load());
}
