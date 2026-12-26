// tests/test_c4_runtime.cpp: C4 unit tests (LazyServiceThread, ModuleThread/Poster G440,
// ConfinedPublisher G337, Task<T>/TaskTracker S9, Lane R4/R5/P9, ReleaseSet S7, prepared report_failure S4/S10).
#include "check.hpp"
#include "secret_scan.hpp"

#include <logos/sdk/provider.hpp>
#include <logos/sdk/runtime.hpp>
#include <logos/sdk/task.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#if LOGOS_SDK_EXCEPTIONS
#include <stdexcept>
#endif
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace logos::sdk;

Task<int> add_async(CompletionCell<int>& cell, int extra) {
    const int v = co_await cell;
    co_return v + extra;
}

Task<void> run_add_into(CompletionCell<int>& cell, std::atomic<int>& out, std::mutex& mu,
                        std::condition_variable& cv, bool& done) {
    const int sum = co_await add_async(cell, 5);
    out.store(sum, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mu);
        done = true;
    }
    cv.notify_one();
}

struct DropCounter {
    std::atomic<int>* drops = nullptr;
    DropCounter() = default;
    explicit DropCounter(std::atomic<int>* d) : drops(d) {}
    DropCounter(const DropCounter&) = delete;
    DropCounter& operator=(const DropCounter&) = delete;
    DropCounter(DropCounter&& o) noexcept : drops(std::exchange(o.drops, nullptr)) {}
    DropCounter& operator=(DropCounter&& o) noexcept {
        if (this != &o) {
            if (drops) drops->fetch_add(1, std::memory_order_relaxed);
            drops = std::exchange(o.drops, nullptr);
        }
        return *this;
    }
    ~DropCounter() {
        if (drops) drops->fetch_add(1, std::memory_order_relaxed);
    }
};

Task<void> suspend_holding_raii(CompletionCell<int>& cell, DropCounter dc) {
    (void)dc;
    (void)co_await cell;
}

// --- LazyServiceThread (Fable S8) ----------------------------------------------------------------

TEST(c4_lazy_service_thread_unused_starts_no_thread) {
    LazyServiceThread svc;
    CHECK(!svc.was_started());
    svc.close();
    CHECK(!svc.was_started());
    CHECK(!svc.post(Closure([] {})));
}

TEST(c4_lazy_service_thread_starts_on_first_post) {
    LazyServiceThread svc;
    CHECK(!svc.was_started());
    std::mutex mu;
    std::condition_variable cv;
    bool ran = false;
    bool on_svc_thread = false;
    CHECK(svc.post(Closure([&] {
        on_svc_thread = svc.runs_on_this_thread();
        {
            std::lock_guard<std::mutex> lock(mu);
            ran = true;
        }
        cv.notify_one();
    })));
    {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return ran; });
    }
    CHECK(svc.was_started());
    CHECK(on_svc_thread);
    svc.close();
}

// --- ModuleThread & Poster post gate (G440) ------------------------------------------------------

TEST(c4_module_thread_and_poster_gate) {
    FailedState failed;
    auto mt = std::make_shared<ModuleThreadState>(&failed, nullptr, nullptr);
    CHECK(mt->start());
    Poster poster(mt);
    CHECK(!poster.runs_on_this_thread());

    bool ran_on_mod = false;
    CHECK(mt->call_sync([&] { ran_on_mod = poster.runs_on_this_thread(); }));
    CHECK(ran_on_mod);

    mt->close();

    // Post after close is refused and drops closure on the posting thread (G440).
    const std::thread::id caller_tid = std::this_thread::get_id();
    std::thread::id drop_tid{};
    struct ProbeDrop {
        std::thread::id* out;
        ProbeDrop(std::thread::id* p) : out(p) {}
        ProbeDrop(const ProbeDrop&) = delete;
        ProbeDrop(ProbeDrop&& o) noexcept : out(std::exchange(o.out, nullptr)) {}
        ~ProbeDrop() {
            if (out) *out = std::this_thread::get_id();
        }
    };
    ProbeDrop pd(&drop_tid);
    const bool accepted = poster.post([d = std::move(pd)] { (void)d; });
    CHECK(!accepted);
    CHECK(drop_tid == caller_tid);
    CHECK(poster.posts_refused() >= 1u);
}

// --- the id of a thread that has ended -----------------------------------------------------------

// Closes an executor whose thread ran, then closes and drops it on a later thread that got the same id. The system gives
// the id again at once, mostly; when it does not in 200 threads, nothing is tested, and the line says so.
template <class E>
void later_thread_with_the_same_id(const char* name, std::unique_ptr<E> ex) {
    std::atomic<bool> ran{false};
    std::thread::id was{};
    CHECK(ex->post(Closure([&] {
        was = std::this_thread::get_id();
        ran.store(true, std::memory_order_release);
    })));
    while (!ran.load(std::memory_order_acquire)) std::this_thread::yield();
    ex->close();
    int tries = 0;
    while (ex != nullptr && ++tries <= 200) {
        std::thread([&] {
            if (std::this_thread::get_id() != was) return;
            CHECK(!ex->runs_on_this_thread());
            ex->close();
            ex.reset();
        }).join();
    }
    if (ex != nullptr) std::printf("     race: %s: no later thread got the id\n", name);
}

TEST(c4_a_later_thread_is_not_taken_for_an_ended_one) {
    auto serial = std::make_unique<SerialExecutor>();
    CHECK(serial->start());
    later_thread_with_the_same_id("SerialExecutor", std::move(serial));
    later_thread_with_the_same_id("LazyServiceThread", std::make_unique<LazyServiceThread>());
    FailedState failed;
    auto module = std::make_unique<ModuleThreadState>(&failed, nullptr, nullptr);
    CHECK(module->start());
    later_thread_with_the_same_id("ModuleThreadState", std::move(module));
}

// As a host whose views come and go in one process: each session has a service thread of its own, and what is left of an
// earlier one may be let go of on a later one's.
TEST(c4_service_threads_that_come_and_go) {
    struct Ended {
        std::unique_ptr<LazyServiceThread> service;
        std::thread::id id;
    };
    std::vector<Ended> ended;
    int again = 0;
    for (int i = 0; i < 100; ++i) {
        auto service = std::make_unique<LazyServiceThread>();
        std::thread::id id{};
        CHECK(service->post(Closure([&, own = service.get()] {
            id = std::this_thread::get_id();
            CHECK(own->runs_on_this_thread());
            for (auto it = ended.begin(); it != ended.end();) {
                CHECK(!it->service->runs_on_this_thread());
                if (it->id == id) {
                    ++again;
                    it = ended.erase(it);
                } else {
                    ++it;
                }
            }
        })));
        std::atomic<bool> over{false};
        CHECK(service->post(Closure([&] { over.store(true, std::memory_order_release); })));
        while (!over.load(std::memory_order_acquire)) std::this_thread::yield();
        service->close();
        ended.push_back({std::move(service), id});
    }
    if (again == 0) std::printf("     race: no service thread got the id of an earlier one\n");
}

// What a closure holds goes with it: on the thread when it ran there, up to the last one, and on the closing thread when
// it was still queued. Each knows where it is, and one on the closing thread waits for nothing.
template <class E>
void closures_at_the_close(E& ex, const std::function<bool()>& sync) {
    struct AtEnd {
        std::function<void()> f;
        explicit AtEnd(std::function<void()> fn) : f(std::move(fn)) {}
        AtEnd(AtEnd&& o) noexcept : f(std::exchange(o.f, nullptr)) {}
        ~AtEnd() {
            if (f) f();
        }
    };
    std::atomic<bool> begun{false};
    std::atomic<bool> go_on{false};
    int last_ran = -1, last_sync = -1, queued = -1, queued_sync = -1;
    std::thread::id queued_on{};
    CHECK(ex.post(Closure([&, end = AtEnd([&] {
                               last_ran = ex.runs_on_this_thread();
                               last_sync = sync();
                           })] {
        begun.store(true, std::memory_order_release);
        while (!go_on.load(std::memory_order_acquire)) std::this_thread::yield();
    })));
    CHECK(ex.post(Closure([&, end = AtEnd([&] {
                               queued = ex.runs_on_this_thread();
                               queued_sync = sync();
                               queued_on = std::this_thread::get_id();
                           })] { CHECK(false); })));
    while (!begun.load(std::memory_order_acquire)) std::this_thread::yield();
    std::thread closes([&] {
        const std::thread::id me = std::this_thread::get_id();
        ex.close();
        CHECK(queued_on == me);
    });
    while (ex.post(Closure([] {}))) std::this_thread::yield();  // refused once the close has begun
    go_on.store(true, std::memory_order_release);
    closes.join();
    CHECK_EQ(last_ran, 1);
    CHECK_EQ(last_sync, 1);
    CHECK_EQ(queued, 0);
    CHECK_EQ(queued_sync, 0);
}

TEST(c4_closures_let_go_of_at_the_close) {
    SerialExecutor serial;
    CHECK(serial.start());
    closures_at_the_close(serial, [&] { return serial.runs_on_this_thread(); });
    LazyServiceThread service;
    closures_at_the_close(service, [&] { return service.runs_on_this_thread(); });
    FailedState failed;
    ModuleThreadState module(&failed, nullptr, nullptr);
    CHECK(module.start());
    closures_at_the_close(module, [&] {
        bool ran = false;
        return module.call_sync([&] { ran = true; }, /*system=*/true) && ran;
    });
}

// --- ConfinedPublisher G337 (64 events, 1 MiB, drain-before-join, refusal tracking) --------------

struct PubHarness {
    std::atomic<bool> hold{false};
    std::atomic<bool> holding{false};
    std::atomic<int> delivered{0};
    std::atomic<int> rc{LOGOS_OK};

    static logos_error_code_t op(void* ud, const char*, const std::uint8_t*, std::size_t) {
        auto* h = static_cast<PubHarness*>(ud);
        if (h->hold.load(std::memory_order_acquire)) {
            h->holding.store(true, std::memory_order_release);
            while (h->hold.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            h->holding.store(false, std::memory_order_release);
        }
        h->delivered.fetch_add(1, std::memory_order_relaxed);
        return static_cast<logos_error_code_t>(h->rc.load(std::memory_order_acquire));
    }
};

TEST(c4_confined_publisher_bounds_and_drain) {
    PubHarness h;
    ConfinedPublisher pub;
    CHECK(pub.start(&PubHarness::op, &h));

    // 1. Hold first event inside callback; next 64 fit, 65th fails NOT_READY.
    h.hold.store(true, std::memory_order_release);
    CHECK(pub.enqueue("ev", std::vector<std::uint8_t>{0xa0}).has_value());
    while (!h.holding.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    int accepted = 0, refused = 0;
    for (int i = 0; i < 80; ++i) {
        auto r = pub.enqueue("ev", std::vector<std::uint8_t>{0xa0});
        if (r) {
            ++accepted;
        } else {
            CHECK(r.error().code == ErrorCode::NotReady);
            ++refused;
        }
    }
    CHECK(accepted == 64);
    CHECK(refused == 16);
    h.hold.store(false, std::memory_order_release);

    // 2. Callback refusal tracking & drain-before-join.
    pub.drain_and_close();
    CHECK(h.delivered.load() == 65);
    CHECK(!pub.enqueue("ev", std::vector<std::uint8_t>{0xa0}).has_value());

    // 3. 1 MiB byte bound + callback refusal counter.
    PubHarness h2;
    h2.rc.store(LOGOS_ERR_NOT_AUTHORISED, std::memory_order_release);
    ConfinedPublisher pub2;
    CHECK(pub2.start(&PubHarness::op, &h2));
    h2.hold.store(true, std::memory_order_release);
    CHECK(pub2.enqueue("ev", std::vector<std::uint8_t>(16, 1)).has_value());
    while (!h2.holding.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    int big_acc = 0, big_ref = 0;
    for (int i = 0; i < 12; ++i) {
        auto r = pub2.enqueue("ev", std::vector<std::uint8_t>(131072, 2));  // 128 KiB each -> 8 fit in 1 MiB
        if (r)
            ++big_acc;
        else
            ++big_ref;
    }
    CHECK(big_acc == 8);
    CHECK(big_ref == 4);
    h2.hold.store(false, std::memory_order_release);
    pub2.drain_and_close();
    CHECK(h2.delivered.load() == 9);
    CHECK(pub2.publish_refusals() == 9u);
    CHECK(pub2.last_publish_refusal_code() == static_cast<std::uint32_t>(LOGOS_ERR_NOT_AUTHORISED));
}

#if LOGOS_SDK_EXCEPTIONS
// [SPEC INTERFACE §1.4.1, G276] (A429-SC-09) An event that the queue has no memory for is refused as a module error,
// and its bytes are wiped. Each push is made to fail at its first `new`, until one allocates.
TEST(c4_publish_item_without_memory_is_wiped) {
    PubHarness h;
    ConfinedPublisher pub;
    CHECK(pub.start(&PubHarness::op, &h));
    h.hold.store(true, std::memory_order_release);
    CHECK(pub.enqueue("ev", std::vector<std::uint8_t>{0xa0}).has_value());
    while (!h.holding.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const std::string secret = secret_scan::long_secret();
    bool threw = false;
    secret_scan::start();
    for (int i = 0; i < 64 && !threw; ++i) {  // up to the queue's bound, past one block of either library's deque
        std::vector<std::uint8_t> data(secret.begin(), secret.end());
        std::string id("ev");
        secret_scan::fail_new(1);
        auto r = pub.enqueue(std::move(id), std::move(data));
        threw = secret_scan::fail_new(0) == 0;
        CHECK(r.has_value() != threw);
        if (threw && !r) CHECK(r.error().code == ErrorCode::Module);
    }
    CHECK_EQ(secret_scan::stop(), 0);
    CHECK(threw);
    h.hold.store(false, std::memory_order_release);
    pub.drain_and_close();
}
#endif

// --- Task<T> & TaskTracker (Fable C1/S9) ---------------------------------------------------------

TEST(c4_task_posted_resume_and_destroy_suspended) {
    LazyServiceThread svc;
    TaskTracker tracker;
    CHECK(svc.ensure_started());

    // 1. Nested co_await completes via posted resume on service thread.
    CompletionCell<int> cell(svc);
    std::atomic<int> out{0};
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    CHECK(spawn_root(run_add_into(cell, out, mu, cv, done), tracker, svc));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(cell.complete(37));
    {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return done; });
    }
    CHECK(out.load() == 42);

    // 2. Suspended coroutine frame destroyed at step 4 runs RAII destructors once (Fable S9).
    CompletionCell<int> never_done(svc);
    std::atomic<int> drops{0};
    CHECK(spawn_root(suspend_holding_raii(never_done, DropCounter(&drops)), tracker, svc));
    // Wait until coroutine reaches its suspension point on svc.
    {
        std::mutex m2;
        std::condition_variable cv2;
        bool synced = false;
        CHECK(svc.post(Closure([&] {
            std::lock_guard<std::mutex> lock(m2);
            synced = true;
            cv2.notify_one();
        })));
        std::unique_lock<std::mutex> lock(m2);
        cv2.wait(lock, [&] { return synced; });
    }
    CHECK(tracker.live_tasks() == 1u);
    CHECK(drops.load() == 0);
    svc.close();
    tracker.destroy_all();
    CHECK(tracker.live_tasks() == 0u);
    CHECK(drops.load() == 1);
}

#if LOGOS_SDK_EXCEPTIONS
// (A429-SC-09) A root that runs out of memory while it is set up is not left behind: whichever `new` fails, the task it
// was given is destroyed once, or it is posted.
TEST(c4_spawn_root_out_of_memory_destroys_the_task) {
    const std::string method(64, 'm');  // past the small-string buffer, so its copy allocates
    bool spawned = false;
    int n = 1;
    for (; n < 50 && !spawned; ++n) {
        LazyServiceThread svc;
        TaskTracker tracker;
        CHECK(svc.ensure_started());
        CompletionCell<int> never_done(svc);
        std::atomic<int> drops{0};
        Task<void> task = suspend_holding_raii(never_done, DropCounter(&drops));
        secret_scan::fail_new(n);
        spawned = spawn_root(std::move(task), tracker, svc, nullptr, nullptr, nullptr, method);
        secret_scan::fail_new(0);
        if (!spawned) CHECK_EQ(drops.load(), 1);
        svc.close();
        tracker.destroy_all();
        CHECK_EQ(drops.load(), 1);
    }
    CHECK(spawned);
    CHECK(n > 2);  // the frame's `new` and the name's failed first
}
#endif

// --- Blocking Lanes (Fable R4/R5/P9) -------------------------------------------------------------

struct SimpleJob final : LaneJobBase {
    std::atomic<bool>* cancel_flag = nullptr;
    std::atomic<bool>* hold_flag = nullptr;
    std::atomic<int>* ran_count = nullptr;
    std::atomic<int>* rejected_code = nullptr;

    std::string_view method() const noexcept override { return "test_job"; }
    bool is_cancelled() const noexcept override { return cancel_flag && cancel_flag->load(std::memory_order_acquire); }
    void run() override {
        if (hold_flag) {
            while (hold_flag->load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (ran_count) ran_count->fetch_add(1, std::memory_order_relaxed);
    }
    void reject(ErrorCode code) noexcept override {
        if (rejected_code) rejected_code->store(static_cast<int>(code), std::memory_order_release);
    }
};

TEST(c4_lane_refuse_cancel_and_close) {
    FailedState failed;
    Lane lane(LaneConfig{.name = "refuse",
                         .workers = 1,
                         .queue_bound = 1,
                         .full_policy = FullQueuePolicy::Refuse,
                         .destroy_policy = DestroyPolicy::Join},
              &failed, nullptr, nullptr);
    CHECK(lane.start());

    std::atomic<bool> hold{true};
    std::atomic<int> ran1{0}, ran2{0}, rej2{-1}, rej3{-1};
    std::atomic<bool> cancel2{false};

    auto j1 = std::make_shared<SimpleJob>();
    j1->hold_flag = &hold;
    j1->ran_count = &ran1;
    CHECK(lane.submit(j1) == LaneSubmitStatus::Accepted);

    // Wait until j1 is picked up by the single worker.
    while (lane.running_jobs() == 0u) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    // j2 fills the queue (bound=1); j3 is refused immediately.
    auto j2 = std::make_shared<SimpleJob>();
    j2->cancel_flag = &cancel2;
    j2->ran_count = &ran2;
    j2->rejected_code = &rej2;
    CHECK(lane.submit(j2) == LaneSubmitStatus::Accepted);

    auto j3 = std::make_shared<SimpleJob>();
    j3->rejected_code = &rej3;
    CHECK(lane.submit(j3) == LaneSubmitStatus::Refused);

    // Cancel j2 while queued -> removed without running, completed CANCELLED.
    cancel2.store(true, std::memory_order_release);
    lane.sweep_cancelled();
    CHECK(rej2.load() == static_cast<int>(ErrorCode::Cancelled));
    CHECK(ran2.load() == 0);

    // Queue j3 again, then close lane -> j3 completed NOT_READY, j1 joined after hold releases.
    CHECK(lane.submit(j3) == LaneSubmitStatus::Accepted);
    std::thread unholder([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        hold.store(false, std::memory_order_release);
    });
    lane.close();
    unholder.join();
    CHECK(ran1.load() == 1);
    CHECK(rej3.load() == static_cast<int>(ErrorCode::NotReady));
}

// --- ReleaseSet (Fable S7) & Prepared report_failure (Fable S4/P6/S10) ---------------------------

struct CountRelease final : ReleaseEntry {
    std::atomic<int>* count;
    explicit CountRelease(std::atomic<int>* c) : count(c) {}
    void release_now() noexcept override { count->fetch_add(1, std::memory_order_relaxed); }
};

#if LOGOS_SDK_EXCEPTIONS
// A lane that cannot start one of its workers is not created, and leaves none of the others running.
TEST(c4_lane_whose_worker_cannot_start_is_refused) {
    int refused = 0;
    bool started = false;
    for (int n = 1; n < 100 && !started; ++n) {  // each allocation of the start fails in turn
        Lane lane(LaneConfig{.name = "three", .workers = 3}, nullptr, nullptr, nullptr);
        secret_scan::fail_new(n);
        started = lane.start();
        secret_scan::fail_new(0);
        if (!started) ++refused;
    }
    CHECK(started);
    CHECK(refused > 3);
}

// Nor does one that cannot be made end the process.
TEST(c4_lane_without_memory_throws) {
    bool failed = true;
    for (int n = 1; n < 20 && failed; ++n) {
        std::optional<Lane> lane;
        secret_scan::fail_new(n);
        const bool made = catch_all([&] { lane.emplace(LaneConfig{}, nullptr, nullptr, nullptr); });
        failed = secret_scan::fail_new(0) == 0;
        CHECK(made == !failed);
    }
    CHECK(!failed);
}
#endif

TEST(c4_release_set_one_releaser_per_entry) {
    ReleaseSet set;
    std::atomic<int> count{0};
    const auto id = set.insert(std::make_shared<CountRelease>(&count));
    CHECK(set.release_one(id));
    CHECK(!set.release_one(id));
    set.sweep_all();
    CHECK(count.load() == 1);
}

struct HookRelease final : ReleaseEntry {
    std::function<void()> hook;
    explicit HookRelease(std::function<void()> h) : hook(std::move(h)) {}
    void release_now() noexcept override { hook(); }
};

bool soon(const std::function<bool()>& done) {
    for (int i = 0; i < 2500 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return done();
}

// Gone is released: whoever waits for it returns after the one that took it.
TEST(c4_release_set_waits_for_a_release_on_another_thread) {
    for (const bool sweeps : {false, true}) {
        ReleaseSet set;
        std::atomic<bool> in{false};
        std::atomic<bool> go{false};
        std::atomic<bool> over{false};
        const auto id = set.insert(std::make_shared<HookRelease>([&] {
            in.store(true);
            if (!soon([&] { return go.load(); })) std::abort();
            over.store(true);
        }));
        std::thread first([&] {
            if (sweeps) return set.sweep_all();
            (void)set.release_one(id);
        });
        CHECK(soon([&] { return in.load(); }));
        CHECK(!set.release_one(id));
        CHECK(!over.load());
        std::atomic<int> early{-1};
        std::atomic<bool> begun{false};
        std::thread second([&] {
            begun.store(true);
            set.release_and_wait(id);
            early.store(over.load() ? 0 : 1);
        });
        CHECK(soon([&] { return begun.load(); }));
        for (int i = 0; i < 50 && early.load() == -1; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        go.store(true);
        first.join();
        second.join();
        CHECK_EQ(early.load(), 0);
    }
}

// The sweep takes one at a time: what the release of one waits for may release the next itself, and wait for nobody.
TEST(c4_release_set_sweep_leaves_the_next_entry) {
    ReleaseSet set;
    std::uint64_t ids[2] = {0, 0};
    std::atomic<int> released{0};
    std::atomic<bool> inside{false};
    for (auto& id : ids) {
        id = set.insert(std::make_shared<HookRelease>([&] {
            if (released.fetch_add(1) > 0) return;
            std::atomic<bool> done{false};
            std::thread callback([&] {  // whichever of the two it is not
                for (const auto other : ids) {
                    if (set.lookup(other) != nullptr) inside.store(set.release_one(other));
                }
                done.store(true);
            });
            if (!soon([&] { return done.load(); })) std::abort();  // a deadlock
            callback.join();
        }));
    }
    set.sweep_all();
    CHECK_EQ(released.load(), 2);
    CHECK(inside.load());
}

// Two, or three, that are inside their releases and each want the next one's: somebody goes on.
TEST(c4_release_set_releases_that_want_each_other_end) {
    for (int n = 1; n < 4; ++n) {
        ReleaseSet set;
        std::vector<std::uint64_t> ids(static_cast<std::size_t>(n), 0);
        std::atomic<int> in{0};
        std::atomic<int> out{0};
        for (int k = 0; k < n; ++k) {
            ids[static_cast<std::size_t>(k)] = set.insert(std::make_shared<HookRelease>([&, k] {
                in.fetch_add(1);
                if (!soon([&] { return in.load() == n; })) std::abort();
                const auto next = ids[static_cast<std::size_t>((k + 1) % n)];
                if (set.lookup(next) != nullptr) std::abort();
                set.release_and_wait(next);
            }));
        }
        std::vector<std::thread> threads;
        for (const auto id : ids) {
            threads.emplace_back([&, id] {
                (void)set.release_one(id);
                out.fetch_add(1);
            });
        }
        if (!soon([&] { return out.load() == n; })) std::abort();  // a deadlock
        for (auto& t : threads) t.join();
        set.sweep_all();
    }
}

struct MockPreparedRc {
    std::atomic<int> prepares{0};
    std::atomic<int> submits{0};
    std::atomic<int> releases{0};
    std::atomic<bool> in_complete{false};
    std::atomic<bool> released_in_complete{false};
    std::string last_method;

    struct CallBox {
        MockPreparedRc* host;
        logos_async_callbacks_t cbs;
    };

    static void call_submit(logos_async_call_t* c) {
        auto* b = static_cast<CallBox*>(c->state);
        b->host->submits.fetch_add(1, std::memory_order_relaxed);
        b->host->in_complete.store(true, std::memory_order_release);
        b->cbs.complete(b->cbs.user_data, ok_result(), nullptr, 0, logos_response_owner_t{});
        b->host->in_complete.store(false, std::memory_order_release);
    }
    static void call_cancel(logos_async_call_t*) {}
    static void call_release(logos_async_call_t* c) {
        auto* b = static_cast<CallBox*>(c->state);
        if (b->host->in_complete.load(std::memory_order_acquire)) {
            b->host->released_in_complete.store(true, std::memory_order_release);
        }
        b->host->releases.fetch_add(1, std::memory_order_relaxed);
        delete b;
    }

    static logos_result_t prepare_call(const logos_runtime_control_binding_t* b, const char* method,
                                       const std::uint8_t*, std::size_t, const logos_async_options_t*,
                                       const logos_async_callbacks_t* cbs, logos_async_call_t* out_call) {
        auto* host = static_cast<MockPreparedRc*>(b->state);
        host->prepares.fetch_add(1, std::memory_order_relaxed);
        host->last_method = method ? method : "";
        static const logos_async_call_vtable_t vt = {
            kAsyncCallAbiVersion,
            sizeof(logos_async_call_vtable_t),
            &call_submit,
            &call_cancel,
            &call_release,
        };
        out_call->vtable = &vt;
        out_call->state = new CallBox{host, *cbs};
        return ok_result();
    }
};

TEST(c4_prepared_report_failure_handoff_and_deferred) {
    MockPreparedRc mock;
    logos_runtime_control_vtable_t vt{};
    vt.abi_version = kRuntimeControlVtableAbiVersion;
    vt.struct_size = sizeof(vt);
    vt.prepare_call = &MockPreparedRc::prepare_call;
    logos_runtime_control_binding_t rc{&vt, &mock};

    auto set = std::make_shared<ReleaseSet>();
    LazyServiceThread svc;

    // Direct prepared report_failure: completion hands release to service thread (never inline).
    submit_prepared_report_failure(&rc, set, &svc, "panic in `foo`");
    // Deferred report_failure (Fable S10): submits from service thread.
    submit_prepared_report_failure_deferred(&rc, set, &svc, "panic in `end_cb`");

    // Wait briefly then sweep & close service thread.
    const auto start = std::chrono::steady_clock::now();
    while (mock.releases.load() < 2 &&
           std::chrono::steady_clock::now() - start < std::chrono::milliseconds(2000)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    set->sweep_all();
    svc.close();
    set->sweep_all();

    CHECK(mock.prepares.load() == 2);
    CHECK(mock.submits.load() == 2);
    CHECK(mock.releases.load() == 2);
    CHECK(!mock.released_in_complete.load());
    CHECK(mock.last_method == "report_failure");
}

}  // namespace
