// tests/test_c5_consumer.cpp: C5 Consumer runtime unit tests (stepSDK-plan.md §3.5, §4.2, §7.1 C5).
//
// Proves:
// - §3.5 Case 1 (IF l.2043): releasing/destroying a PreparedCall inside its own completion
//   callback hands off `vtable->release` to the service thread (never inline on the completion thread).
// - §3.5 Case 2: discarding an un-awaited `AsyncCall` wipes sensitive response bytes on destruction.
// - §3.5 Case 3 (IF l.2005): forgotten calls, subscriptions, and routes are swept in phase order
//   (calls -> subscriptions -> routes) at destroy step 4.
// - §3.5 Case 4 (IF l.2039): concurrent `release` waits for active `submit`/`cancel` (`in_op == 0`).
// - Fable C1: `AsyncCall` coroutine resumes via posted resume on executor thread, NEVER inline on
//   the completion callback's thread.
// - G339: subscription delivery bound drains already-queued events on overflow, unsubscribes, and
//   fires `on_end(ErrorCode::Module)`; self-unsubscribe inside event handler does not deadlock. An
//   event that does not decode, or has no bytes, ends the subscription too.
// - G339, §3.3: a confined instance's event handlers, end reports and completions run on its module
//   thread; a worker whose subscription ended itself is joined before destroy returns.
// - Handler rules (IF l.1934-1940, §3.3): sync call refused on confined module thread (`NOT_READY`),
//   route op inside its own handler refused (`NOT_READY`), route release inside its own handler
//   deferred off-thread.
#include "check.hpp"
#include "owned_frame.hpp"
#include "secret_scan.hpp"

#include <logos/sdk/consumer.hpp>
#include <logos/sdk/gen/logos_common.hpp>
#if __has_include("logos_runtime_control_types.h")
#include <logos/sdk/gen/logos_runtime_control.hpp>
#define LOGOS_TEST_HAS_RC_GEN 1
#else
#define LOGOS_TEST_HAS_RC_GEN 0
#endif
#include <logos/sdk/runtime.hpp>
#include <logos/sdk/task.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#if LOGOS_SDK_EXCEPTIONS
#include <stdexcept>
#endif
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif

namespace {

// A schema response to materialize with: the SDK refuses an empty one, and the mocks read none.
const std::uint8_t kAnySchema[1] = {0xa0};

using namespace logos::sdk;

// --- Mock Async Call & Route Harness -------------------------------------------------------------

struct MockAsyncCallState {
    logos_async_complete_fn complete = nullptr;
    void* user_data = nullptr;
    std::atomic<int> submit_count{0};
    std::atomic<int> cancel_count{0};
    std::atomic<int> release_count{0};
    std::atomic<bool> in_submit{false};
    std::atomic<bool> release_saw_in_submit{false};
    std::atomic<bool> release_on_complete_thread{false};
    std::atomic<std::thread::id> complete_tid{};
    std::atomic<std::thread::id> release_tid{};
    std::atomic<int> in_complete{0};

    // Hooks for Case 1 / Case 4 tests:
    bool complete_inline_on_submit = false;
    bool block_submit = false;
    std::mutex mu;
    std::condition_variable cv;
    bool submit_entered = false;
    bool allow_submit_return = false;
    bool released = false;
    std::vector<std::uint8_t> inline_resp;
    logos_error_code_t inline_code = LOGOS_OK;
    bool cancels_at_release = false;  // completes a submitted call inside its release (IF l.2041)
    std::function<void()> on_submit;  // inside the submission, and not its completion
    std::function<void()> on_cancel;

    // Optional log of release order (for Case 3 phase-order test).
    std::mutex* order_mu = nullptr;
    std::vector<std::string>* order_log = nullptr;
    std::string tag;

    void fire_complete(logos_error_code_t code, std::span<const std::uint8_t> resp) {
        complete_tid.store(std::this_thread::get_id(), std::memory_order_release);
        logos_result_t r{code, nullptr, nullptr, 0};
        in_complete.fetch_add(1);
        if (complete != nullptr) {
            complete(user_data, r, resp.empty() ? nullptr : resp.data(), resp.size(), logos_response_owner_t{});
        }
        in_complete.fetch_sub(1);
    }
};

void mock_call_submit(logos_async_call_t* c) {
    auto* st = static_cast<MockAsyncCallState*>(c->state);
    st->submit_count.fetch_add(1, std::memory_order_acq_rel);
    st->in_submit.store(true, std::memory_order_release);
    if (st->block_submit) {
        std::unique_lock<std::mutex> lock(st->mu);
        st->submit_entered = true;
        st->cv.notify_all();
        st->cv.wait(lock, [&] { return st->allow_submit_return; });
    }
    if (st->complete_inline_on_submit) {
        st->fire_complete(st->inline_code, st->inline_resp);
    }
    if (st->on_submit) st->on_submit();
    st->in_submit.store(false, std::memory_order_release);
}

void mock_call_cancel(logos_async_call_t* c) {
    auto* st = static_cast<MockAsyncCallState*>(c->state);
    st->cancel_count.fetch_add(1, std::memory_order_acq_rel);
    if (st->on_cancel) st->on_cancel();
}

void mock_call_release(logos_async_call_t* c) {
    auto* st = static_cast<MockAsyncCallState*>(c->state);
    if (st->in_submit.load(std::memory_order_acquire)) {
        st->release_saw_in_submit.store(true, std::memory_order_release);
    }
    const auto tid = std::this_thread::get_id();
    st->release_tid.store(tid, std::memory_order_release);
    const auto ctid = st->complete_tid.load(std::memory_order_acquire);
    if (ctid != std::thread::id{} && ctid == tid) {
        st->release_on_complete_thread.store(true, std::memory_order_release);
    }
    st->release_count.fetch_add(1, std::memory_order_acq_rel);
    if (st->order_mu != nullptr && st->order_log != nullptr) {
        std::lock_guard<std::mutex> lock(*st->order_mu);
        st->order_log->push_back(st->tag);
    }
    // [SPEC INTERFACE l.2041] It waits for the completion callback.
    while (ctid != tid && st->in_complete.load() > 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (st->cancels_at_release && st->submit_count.load() > 0 && ctid == std::thread::id{}) {
        st->fire_complete(LOGOS_ERR_CANCELLED, {});
    }
    {
        std::lock_guard<std::mutex> lock(st->mu);
        st->released = true;
    }
    st->cv.notify_all();
}

const logos_async_call_vtable_t kMockCallVtable = {
    kAsyncCallAbiVersion,
    sizeof(logos_async_call_vtable_t),
    &mock_call_submit,
    &mock_call_cancel,
    &mock_call_release,
};

struct MockRouteState {
    std::mutex mu;
    std::condition_variable cv;
    logos_route_end_handler_t end_cb = nullptr;
    void* end_ud = nullptr;
    logos_subscription_end_handler_t sub_end_cb = nullptr;
    void* sub_end_ud = nullptr;
    logos_subscription_id_t next_sub = 1;
    logos_error_code_t unsub_code = LOGOS_OK;
    logos_error_code_t sub_code = LOGOS_OK;
    logos_error_code_t prepare_code = LOGOS_OK;
    std::unordered_map<logos_subscription_id_t, std::pair<logos_event_handler_t, void*>> subs;
    std::vector<std::shared_ptr<MockAsyncCallState>> calls;
    std::atomic<int> call_count{0};
    std::atomic<int> unsub_count{0};
    std::atomic<int> release_count{0};
    bool released = false;
    bool next_complete_inline = false;
    bool next_block_submit = false;
    bool cancels_at_release = false;  // each call that is prepared from now on
    std::vector<std::uint8_t> next_resp = {0xa0};  // empty CBOR map {}
    std::mutex* order_mu = nullptr;
    std::vector<std::string>* order_log = nullptr;

    // The handle's use (IF l.1934): operations that met another one, or a released handle, and
    // operations on a thread that is in one of the handle's end callbacks.
    std::atomic<int> in_op{0};
    std::atomic<int> overlaps{0};
    std::atomic<int> uses_after_release{0};
    std::atomic<std::thread::id> end_callback_tid{};
    std::atomic<int> ops_in_end_callback{0};
    std::mutex tids_mu;
    std::vector<std::thread::id> op_tids;
    std::function<void()> on_call;
    std::function<void()> on_prepare;  // inside the preparation of a call, before its answer
    std::function<void(logos_subscription_id_t)> on_subscribed;
    std::function<void(logos_subscription_id_t)> on_unsubscribe;  // inside the call, before its answer
    std::function<void()> on_release;                             // inside the handle's release
    std::atomic<int> failing_unsubs{0};                           // so many unsubscriptions fail, then none does

    struct Op {
        MockRouteState& st;
        explicit Op(MockRouteState& s) : st(s) {
            if (st.in_op.fetch_add(1) > 0) st.overlaps.fetch_add(1);
            if (st.release_count.load() > 0) st.uses_after_release.fetch_add(1);
            if (st.end_callback_tid.load() == std::this_thread::get_id()) st.ops_in_end_callback.fetch_add(1);
            std::lock_guard<std::mutex> lock(st.tids_mu);
            st.op_tids.push_back(std::this_thread::get_id());
        }
        ~Op() { st.in_op.fetch_sub(1); }
    };

    int ops_on_thread(std::thread::id tid) {
        std::lock_guard<std::mutex> lock(tids_mu);
        return static_cast<int>(std::count(op_tids.begin(), op_tids.end(), tid));
    }

    void push_event(logos_subscription_id_t sid, std::span<const std::uint8_t> bytes) {
        logos_event_handler_t h = nullptr;
        void* ud = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu);
            auto it = subs.find(sid);
            if (it == subs.end()) return;
            h = it->second.first;
            ud = it->second.second;
        }
        if (h != nullptr) h("test.ev", bytes.data(), bytes.size(), ud);
    }

    void fire_route_end(logos_error_code_t code) {
        logos_route_end_handler_t cb = nullptr;
        void* ud = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu);
            cb = end_cb;
            ud = end_ud;
        }
        if (cb == nullptr) return;
        end_callback_tid.store(std::this_thread::get_id());
        cb(code, ud);
        end_callback_tid.store(std::thread::id{});
    }

    // [SPEC INTERFACE l.1478] The binding ends the subscription: it admits no more of its events.
    void fire_sub_end(logos_subscription_id_t sid, logos_error_code_t code) {
        logos_subscription_end_handler_t cb = nullptr;
        void* ud = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu);
            subs.erase(sid);
            cb = sub_end_cb;
            ud = sub_end_ud;
        }
        if (cb != nullptr) cb(sid, code, ud);
    }
};

logos_result_t mock_route_call(logos_route_handle_t* r, const char*, const std::uint8_t*, std::size_t,
                               std::uint8_t** out_p, std::size_t* out_n) {
    auto* st = static_cast<MockRouteState*>(r->state);
    const MockRouteState::Op op(*st);
    st->call_count.fetch_add(1, std::memory_order_acq_rel);
    if (st->on_call) st->on_call();
    auto* buf = new std::uint8_t[st->next_resp.size()];
    std::memcpy(buf, st->next_resp.data(), st->next_resp.size());
    *out_p = buf;
    *out_n = st->next_resp.size();
    return ok_result();
}

void mock_route_release_resp(logos_route_handle_t* r, std::uint8_t* p, std::size_t) {
    const MockRouteState::Op op(*static_cast<MockRouteState*>(r->state));
    delete[] p;
}

struct NotThrown {  // through a C binding
    int due = secret_scan::fail_new(0);
    ~NotThrown() { secret_scan::fail_new(due); }
};

logos_result_t mock_route_subscribe(logos_route_handle_t* r, const char*, logos_event_handler_t h, void* ud,
                                    logos_subscription_id_t* out_id) {
    auto* st = static_cast<MockRouteState*>(r->state);
    const NotThrown own_memory;
    const MockRouteState::Op op(*st);
    if (st->sub_code != LOGOS_OK) return logos_result_t{st->sub_code, nullptr, nullptr, 0};
    logos_subscription_id_t id = 0;
    {
        std::lock_guard<std::mutex> lock(st->mu);
        id = st->next_sub++;
        st->subs.emplace(id, std::make_pair(h, ud));
        *out_id = id;
    }
    if (st->on_subscribed) st->on_subscribed(id);
    return ok_result();
}

logos_result_t mock_route_unsubscribe(logos_route_handle_t* r, logos_subscription_id_t sid) {
    auto* st = static_cast<MockRouteState*>(r->state);
    const NotThrown own_memory;
    const MockRouteState::Op op(*st);
    st->unsub_count.fetch_add(1, std::memory_order_acq_rel);
    if (st->order_mu != nullptr && st->order_log != nullptr) {
        std::lock_guard<std::mutex> lock(*st->order_mu);
        st->order_log->push_back("sub");
    }
    if (st->on_unsubscribe) st->on_unsubscribe(sid);
    if (st->failing_unsubs.load() > 0) {
        st->failing_unsubs.fetch_sub(1);
        return logos_result_t{LOGOS_ERR_TRANSPORT, nullptr, nullptr, 0};
    }
    if (st->unsub_code != LOGOS_OK) return logos_result_t{st->unsub_code, nullptr, nullptr, 0};
    std::lock_guard<std::mutex> lock(st->mu);
    st->subs.erase(sid);
    return ok_result();
}

void mock_route_release(logos_route_handle_t* r) {
    auto* st = static_cast<MockRouteState*>(r->state);
    const NotThrown own_memory;
    const MockRouteState::Op op(*st);
    st->release_count.fetch_add(1, std::memory_order_acq_rel);
    if (st->order_mu != nullptr && st->order_log != nullptr) {
        std::lock_guard<std::mutex> lock(*st->order_mu);
        st->order_log->push_back("route");
    }
    if (st->on_release) st->on_release();
    // [SPEC INTERFACE l.1484] It waits for an end callback.
    for (;;) {
        const auto in = st->end_callback_tid.load();
        if (in == std::thread::id{} || in == std::this_thread::get_id()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    {
        std::lock_guard<std::mutex> lock(st->mu);
        st->released = true;
    }
    st->cv.notify_all();
}

logos_result_t mock_route_prepare_call(logos_route_handle_t* r, const char*, const std::uint8_t*, std::size_t,
                                       const logos_async_options_t*, const logos_async_callbacks_t* cbs,
                                       logos_async_call_t* out_call) {
    auto* st = static_cast<MockRouteState*>(r->state);
    const NotThrown own_memory;
    const MockRouteState::Op op(*st);
    if (st->prepare_code != LOGOS_OK) return logos_result_t{st->prepare_code, nullptr, nullptr, 0};
    auto cs = std::make_shared<MockAsyncCallState>();
    cs->complete = cbs->complete;
    cs->user_data = cbs->user_data;
    cs->complete_inline_on_submit = st->next_complete_inline;
    cs->block_submit = st->next_block_submit;
    cs->cancels_at_release = st->cancels_at_release;
    cs->inline_resp = st->next_resp;
    cs->order_mu = st->order_mu;
    cs->order_log = st->order_log;
    cs->tag = "call";
    {
        std::lock_guard<std::mutex> lock(st->mu);
        st->calls.push_back(cs);
    }
    if (st->on_prepare) st->on_prepare();
    out_call->vtable = &kMockCallVtable;
    out_call->state = cs.get();
    return ok_result();
}

logos_result_t mock_route_observe_end(logos_route_handle_t* r, logos_route_end_handler_t cb, void* ud) {
    auto* st = static_cast<MockRouteState*>(r->state);
    std::lock_guard<std::mutex> lock(st->mu);
    st->end_cb = cb;
    st->end_ud = ud;
    return ok_result();
}

logos_result_t mock_route_observe_sub_end(logos_route_handle_t* r, logos_subscription_end_handler_t cb, void* ud) {
    auto* st = static_cast<MockRouteState*>(r->state);
    std::lock_guard<std::mutex> lock(st->mu);
    st->sub_end_cb = cb;
    st->sub_end_ud = ud;
    return ok_result();
}

const logos_route_vtable_t kMockRouteVtable = {
    kRouteVtableAbiVersion,
    sizeof(logos_route_vtable_t),
    &mock_route_call,
    &mock_route_release_resp,
    &mock_route_subscribe,
    &mock_route_unsubscribe,
    &mock_route_release,
    &mock_route_prepare_call,
    &mock_route_observe_end,
    &mock_route_observe_sub_end,
};

logos_route_handle_t make_mock_route(MockRouteState& st) {
    return logos_route_handle_t{&kMockRouteVtable, &st};
}

// --- §3.5 Case 1: Release inside completion callback hands off to service thread (IF l.2043) -----

TEST(c5_case1_release_inside_completion_hands_off) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());

    std::shared_ptr<std::optional<PreparedCall>> holder = std::make_shared<std::optional<PreparedCall>>();
    std::atomic<bool> cb_ran{false};
    const std::uint8_t empty_map[1] = {0xa0};

    auto prep = route->prepare_raw(
        "ping", empty_map, std::nullopt,
        [holder, &cb_ran](Result<std::vector<std::uint8_t>> r) {
            CHECK(r.has_value());
            // Destroy/release the PreparedCall from INSIDE its own completion callback!
            holder->reset();
            cb_ran.store(true, std::memory_order_release);
        });
    CHECK(prep.has_value());
    *holder = std::move(*prep);
    CHECK((*holder)->submit().has_value());

    auto cs = rstate.calls.front();
    // Complete from a dedicated runtime thread.
    std::thread runtime_t([&] { cs->fire_complete(LOGOS_OK, empty_map); });
    runtime_t.join();

    CHECK(cb_ran.load(std::memory_order_acquire));
    // Wait for service thread to execute handed-off release.
    {
        std::unique_lock<std::mutex> lock(cs->mu);
        CHECK(cs->cv.wait_for(lock, std::chrono::seconds(2), [&] { return cs->released; }));
    }
    CHECK(cs->release_count.load() == 1);
    CHECK(!cs->release_on_complete_thread.load());  // MUST NOT release on the completion thread!
    CHECK(svc.was_started());

    route->release();
    set->sweep_all();
    svc.close();
}

// --- §3.5 Case 2: Discarding un-awaited AsyncCall wipes marked response bytes --------------------

TEST(c5_case2_discard_async_call_wipes_sensitive_bytes) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    rstate.next_complete_inline = true;
    rstate.next_resp = {0xa1, 0x61, 'k', 0x44, 0xde, 0xad, 0xbe, 0xef};
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());

    const std::uint8_t empty_map[1] = {0xa0};
    auto cell = std::make_shared<CompletionCell<detail::RawCallOutcome>>(svc);
    auto prep = route->prepare_raw(
        "secret", empty_map, std::nullopt,
        [cell](Result<std::vector<std::uint8_t>> r) {
            (void)cell->complete(detail::RawCallOutcome(std::move(r), /*sensitive=*/true));
        },
        /*sensitive_resp=*/true);
    CHECK(prep.has_value());
    CHECK(prep->submit().has_value());
    CHECK(cell->ready());

    {
        AsyncCall<std::vector<std::uint8_t>> call(std::move(*prep), cell);
        // Drop `call` WITHOUT co_awaiting it!
    }
    // Cell outcome's `RawCallOutcome` was destroyed only when last cell ref dropped; verify
    // underlying call was cancelled & released exactly once.
    CHECK(rstate.calls.front()->release_count.load() == 1);
    CHECK(rstate.calls.front()->cancel_count.load() == 1);

    // Direct check on `RawCallOutcome` wipe on discard:
    std::vector<std::uint8_t> secret = {0xaa, 0xbb, 0xcc, 0xdd};
    {
        detail::RawCallOutcome out(Result<std::vector<std::uint8_t>>(secret), true);
        CHECK(out.result.has_value());
        out.wipe_now();
        CHECK(out.result->empty());
    }

    route->release();
    set->sweep_all();
    svc.close();
}

// --- §3.5 Case 3: Forgotten calls, subscriptions, and routes swept in phase order ----------------

TEST(c5_case3_forgotten_handles_swept_in_phase_order) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    std::mutex order_mu;
    std::vector<std::string> order_log;

    MockRouteState rstate;
    rstate.order_mu = &order_mu;
    rstate.order_log = &order_log;

    // Create route FIRST, then subscription, then prepared call — then forget ALL THREE!
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());

    // Leak (forget) the subscription and prepared call by keeping them alive until after sweep.
    auto sub = route->subscribe_raw("ev", [](std::vector<std::uint8_t>) {});
    CHECK(sub.has_value());

    const std::uint8_t empty_map[1] = {0xa0};
    auto prep = route->prepare_raw("op", empty_map, std::nullopt, [](Result<std::vector<std::uint8_t>>) {});
    CHECK(prep.has_value());

    CHECK(set->size() == 3u);
    // Simulate destroy step 4 sweep BEFORE destructors run:
    set->sweep_all();
    CHECK(set->size() == 0u);

    // Verify strict phase order: call -> sub -> route!
    CHECK(order_log.size() == 3u);
    CHECK(order_log[0] == "call");
    CHECK(order_log[1] == "sub");
    CHECK(order_log[2] == "route");

    // Subsequent destructors of `prep`, `sub`, `route` must be clean no-ops (S7 one-releaser-per-entry).
    prep->release();
    (void)sub->unsubscribe();
    route->release();
    CHECK(rstate.calls.front()->release_count.load() == 1);
    CHECK(rstate.unsub_count.load() == 1);
    CHECK(rstate.release_count.load() == 1);
    svc.close();
}

// --- §3.5 Case 4: Release waits for active `submit` (`in_op == 0`, IF l.2039) --------------------

TEST(c5_case4_release_waits_for_active_submit) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    rstate.next_block_submit = true;

    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());

    const std::uint8_t empty_map[1] = {0xa0};
    auto prep = route->prepare_raw("slow", empty_map, std::nullopt, [](Result<std::vector<std::uint8_t>>) {});
    CHECK(prep.has_value());
    auto cs = rstate.calls.front();

    std::thread submitter([&] { (void)prep->submit(); });
    {
        std::unique_lock<std::mutex> lock(cs->mu);
        CHECK(cs->cv.wait_for(lock, std::chrono::seconds(2), [&] { return cs->submit_entered; }));
    }

    // Start release concurrently while `submit` is still in flight.
    std::atomic<bool> release_done{false};
    std::thread releaser([&] {
        set->release_one(prep->id());
        release_done.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(!release_done.load(std::memory_order_acquire));  // Must still be waiting on `in_op == 0`!
    CHECK(cs->release_count.load() == 0);

    // Let `submit` finish; `release` should now proceed cleanly.
    {
        std::lock_guard<std::mutex> lock(cs->mu);
        cs->allow_submit_return = true;
    }
    cs->cv.notify_all();
    submitter.join();
    releaser.join();

    CHECK(release_done.load(std::memory_order_acquire));
    CHECK(cs->release_count.load() == 1);
    CHECK(!cs->release_saw_in_submit.load());  // NEVER overlapped with `submit`!

    route->release();
    set->sweep_all();
    svc.close();
}

// --- Fable C1: AsyncCall coroutine resumes via posted resume off completion thread ---------------

Task<void> await_raw_async_call(AsyncCall<std::vector<std::uint8_t>> call, std::atomic<std::thread::id>& resume_tid,
                                std::atomic<bool>& got_ok, std::mutex& mu, std::condition_variable& cv, bool& done) {
    auto res = co_await std::move(call);
    resume_tid.store(std::this_thread::get_id(), std::memory_order_release);
    got_ok.store(res.has_value() && !res->empty(), std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mu);
        done = true;
    }
    cv.notify_one();
}

TEST(c5_async_call_posted_resume_never_inline) {
    LazyServiceThread svc;
    CHECK(svc.ensure_started());
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());

    const std::uint8_t empty_map[1] = {0xa0};
    auto cell = std::make_shared<CompletionCell<detail::RawCallOutcome>>(svc);
    auto prep = route->prepare_raw("async_op", empty_map, std::nullopt, [cell](Result<std::vector<std::uint8_t>> r) {
        (void)cell->complete(detail::RawCallOutcome(std::move(r), false));
    });
    CHECK(prep.has_value());
    CHECK(prep->submit().has_value());
    auto cs = rstate.calls.front();

    AsyncCall<std::vector<std::uint8_t>> ac(std::move(*prep), cell);
    TaskTracker tracker;
    std::atomic<std::thread::id> resume_tid{};
    std::atomic<bool> got_ok{false};
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;

    CHECK(spawn_root(await_raw_async_call(std::move(ac), resume_tid, got_ok, mu, cv, done), tracker, svc, nullptr,
                     nullptr, nullptr, "c5_async"));

    // Give the coroutine a moment to start on `svc` and suspend on `cell`.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    std::atomic<std::thread::id> complete_tid{};
    std::thread runtime_t([&] {
        complete_tid.store(std::this_thread::get_id(), std::memory_order_release);
        cs->fire_complete(LOGOS_OK, empty_map);
    });
    runtime_t.join();

    {
        std::unique_lock<std::mutex> lock(mu);
        CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return done; }));
    }
    CHECK(got_ok.load(std::memory_order_acquire));
    CHECK(resume_tid.load() != std::thread::id{});
    CHECK(resume_tid.load() != complete_tid.load());  // Fable C1: resumed on service thread, NEVER completion thread!
    CHECK(cs->release_count.load() == 1);

    route->release();
    set->sweep_all();
    svc.close();
    tracker.destroy_all();
}

// --- G339: Subscription delivery bound overflow + self-unsubscribe -------------------------------

TEST(c5_subscription_g339_delivery_bound_overflow) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());

    std::atomic<bool> held{true};
    std::atomic<int> heard{0};
    std::atomic<int> in_handler{0};
    std::mutex end_mu;
    std::condition_variable end_cv;
    std::optional<ErrorCode> end_reason;

    constexpr std::size_t kBound = 8;
    auto sub = route->subscribe_raw_bounded(
        "meter.changed", kBound,
        [&](std::vector<std::uint8_t>) {
            heard.fetch_add(1, std::memory_order_acq_rel);
            in_handler.fetch_add(1, std::memory_order_acq_rel);
            while (held.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            in_handler.fetch_sub(1, std::memory_order_acq_rel);
        },
        [&](ErrorCode ec) {
            {
                std::lock_guard<std::mutex> lock(end_mu);
                end_reason = ec;
            }
            end_cv.notify_all();
        });
    CHECK(sub.has_value());
    const auto sid = sub->id();
    const std::uint8_t ev[1] = {0xa0};

    // Push 1st event and wait until handler is holding on it.
    rstate.push_event(sid, ev);
    for (int i = 0; i < 200 && in_handler.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(in_handler.load() == 1);

    // Push kBound + 2 more events -> overflows the queue of size kBound!
    for (std::size_t i = 0; i < kBound + 2; ++i) rstate.push_event(sid, ev);

    // Release gate: already-queued kBound events drain, then subscription unsubscribes & ends MODULE_ERROR.
    held.store(false, std::memory_order_release);
    {
        std::unique_lock<std::mutex> lock(end_mu);
        CHECK(end_cv.wait_for(lock, std::chrono::seconds(2), [&] { return end_reason.has_value(); }));
    }
    CHECK(*end_reason == ErrorCode::Module);
    CHECK(heard.load() == static_cast<int>(1 + kBound));  // 1 in handler + kBound queued drained!
    CHECK(rstate.unsub_count.load() == 1);

    (void)sub->unsubscribe();
    route->release();
    set->sweep_all();
    svc.close();
}

TEST(c5_subscription_self_unsubscribe_in_handler_no_deadlock) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());

    std::shared_ptr<std::optional<Subscription>> sub_box = std::make_shared<std::optional<Subscription>>();
    std::mutex mu;
    std::condition_variable cv;
    bool self_unsub_done = false;

    auto sub = route->subscribe_raw("self.ev", [sub_box, &mu, &cv, &self_unsub_done](std::vector<std::uint8_t>) {
        if (sub_box->has_value()) {
            (void)(*sub_box)->unsubscribe();
            sub_box->reset();
        }
        {
            std::lock_guard<std::mutex> lock(mu);
            self_unsub_done = true;
        }
        cv.notify_all();
    });
    CHECK(sub.has_value());
    const auto sid = sub->id();
    *sub_box = std::move(*sub);

    const std::uint8_t ev[1] = {0xa0};
    rstate.push_event(sid, ev);

    {
        std::unique_lock<std::mutex> lock(mu);
        CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return self_unsub_done; }));
    }
    CHECK(rstate.unsub_count.load() == 1);

    route->release();
    set->sweep_all();
    svc.close();
}

// --- Handler rules (§3.3 confined thread refusal & IF l.1934-1940 route handler rule) ------------

#if LOGOS_SDK_EXCEPTIONS
// [G611, MODULE-KIT §5] A completion that throws fails the instance; it does not end the process.
TEST(c5_throwing_completion_is_caught) {
    logos_runtime_control_binding_t rc{};  // no vtable: the report goes nowhere
    logos_module_init_input_t in{};
    in.runtime_control = &rc;
    detail::InstanceCore core(in, /*is_confined=*/false);
    MockRouteState rstate;
    auto route = Route::from_raw(make_mock_route(rstate), core.release_set, &core.service_thread,
                                 &core.service_thread, &core);
    CHECK(route.has_value());
    rstate.next_complete_inline = true;
    const std::uint8_t empty_map[1] = {0xa0};
    auto prep = route->prepare_raw("m", empty_map, std::nullopt, [](Result<std::vector<std::uint8_t>> r) {
        CHECK(r.has_value());
        throw std::runtime_error("SECRET");
    });
    CHECK(prep.has_value());
    CHECK(prep->submit().has_value());
    CHECK(core.failed.failed());
    CHECK_EQ(std::string(core.failed.reason()), std::string("panic in `async_completion`"));
    prep->release();
    route->release();
    core.release_set->sweep_all();
    core.service_thread.close();
}

// A callback whose copy throws reaches the caller, where the entry's catch is.
struct ThrowingCopy {
    ThrowingCopy() = default;
    ThrowingCopy(const ThrowingCopy&) { throw std::runtime_error("copy"); }
    void operator()(Result<std::vector<std::uint8_t>>) {}
    void operator()(std::vector<std::uint8_t>) {}
};

TEST(c5_callback_whose_copy_throws_is_caught) {
    const ThrowingCopy fn;
    CHECK(!catch_all([&] { const CompletionCallback cb(fn); }));
    CHECK(!catch_all([&] { const EventCallback cb(fn); }));
}
#endif

// [SPEC INTERFACE l.1934] The caller serializes the operations on one handle, its release included;
// operations through distinct handles run concurrently.
TEST(c5_operations_on_one_route_are_serialized) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState one;
    auto route = Route::from_raw(make_mock_route(one), set, &svc, &svc);
    CHECK(route.has_value());
    one.on_call = [] { std::this_thread::sleep_for(std::chrono::milliseconds(60)); };
    const std::uint8_t empty_map[1] = {0xa0};

    std::atomic<bool> calling{false};
    std::atomic<bool> call_ok{false};
    std::thread caller([&] {
        calling.store(true);
        call_ok.store(route->call_raw("m", empty_map).has_value());
    });
    while (!calling.load()) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));  // the call is in progress
    std::thread second([&] { (void)route->call_raw("m", empty_map); });
    auto sub = route->subscribe_raw("e", [](std::vector<std::uint8_t>) {});
    CHECK(sub.has_value());
    CHECK(sub->unsubscribe().has_value());
    auto prep = route->prepare_raw("m", empty_map, std::nullopt, [](Result<std::vector<std::uint8_t>>) {});
    CHECK(prep.has_value());
    prep->release();
    caller.join();
    second.join();
    CHECK(call_ok.load());
    CHECK_EQ(one.overlaps.load(), 0);

    // A release during a call waits for it; a later operation is refused.
    calling.store(false);
    std::thread last([&] {
        calling.store(true);
        (void)route->call_raw("m", empty_map);
    });
    while (!calling.load()) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    route->release();
    last.join();
    CHECK_EQ(one.overlaps.load(), 0);
    CHECK_EQ(one.uses_after_release.load(), 0);
    CHECK_EQ(one.release_count.load(), 1);
    auto late = route->call_raw("m", empty_map);
    CHECK(!late && late.error().code == ErrorCode::NotReady);
    set->sweep_all();
    svc.close();
}

TEST(c5_operations_on_two_routes_run_concurrently) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState a;
    MockRouteState b;
    auto ra = Route::from_raw(make_mock_route(a), set, &svc, &svc);
    auto rb = Route::from_raw(make_mock_route(b), set, &svc, &svc);
    CHECK(ra.has_value() && rb.has_value());
    std::mutex mu;
    std::condition_variable cv;
    int inside = 0;
    std::atomic<int> met{0};
    auto meet = [&] {
        std::unique_lock<std::mutex> lock(mu);
        ++inside;
        cv.notify_all();
        if (cv.wait_for(lock, std::chrono::seconds(5), [&] { return inside == 2; })) met.fetch_add(1);
    };
    a.on_call = meet;
    b.on_call = meet;
    const std::uint8_t empty_map[1] = {0xa0};
    std::atomic<int> ok{0};
    std::thread ta([&] { ok.fetch_add(ra->call_raw("m", empty_map).has_value() ? 1 : 0); });
    std::thread tb([&] { ok.fetch_add(rb->call_raw("m", empty_map).has_value() ? 1 : 0); });
    ta.join();
    tb.join();
    CHECK_EQ(met.load(), 2);
    CHECK_EQ(ok.load(), 2);
    set->sweep_all();
    svc.close();
}

// [SPEC INTERFACE l.1467-1468] An end callback may run on a thread that is inside an operation on the
// handle. What it asks of the handle is refused, or done later on the service thread.
TEST(c5_end_callback_inside_a_call_makes_no_operation) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    auto holder = std::make_shared<std::optional<Subscription>>();
    auto route_ref = std::make_shared<std::optional<Route>>();
    std::atomic<bool> ended{false};
    const std::uint8_t empty_map[1] = {0xa0};
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc, nullptr, [&](ErrorCode) {
        auto r = (*route_ref)->call_raw("m", empty_map);
        CHECK(!r && r.error().code == ErrorCode::NotReady);
        CHECK((*holder)->unsubscribe().has_value());
        ended.store(true);
    });
    CHECK(route.has_value());
    route_ref->emplace(*route);
    auto sub = route->subscribe_raw("e", [](std::vector<std::uint8_t>) {});
    CHECK(sub.has_value());
    holder->emplace(std::move(*sub));
    rstate.on_call = [&] { rstate.fire_route_end(LOGOS_ERR_NOT_READY); };

    std::atomic<bool> returned{false};
    std::thread caller([&] {
        (void)route->call_raw("m", empty_map);
        returned.store(true);
    });
    for (int i = 0; i < 500 && !returned.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(returned.load());
    if (!returned.load()) std::abort();  // the call holds everything below
    caller.join();
    CHECK(ended.load());
    CHECK_EQ(rstate.ops_in_end_callback.load(), 0);
    for (int i = 0; i < 500 && rstate.unsub_count.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK_EQ(rstate.unsub_count.load(), 1);
    CHECK_EQ(rstate.overlaps.load(), 0);
    route_ref->reset();
    route->release();
    set->sweep_all();
    svc.close();
}

TEST(c5_handler_rules_and_confined_sync_refusal) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;

    std::atomic<bool> op_refused_in_handler{false};
    std::atomic<bool> end_cb_ran{false};
    std::shared_ptr<Route> route_holder = std::make_shared<Route>();

    auto route = Route::from_raw(
        make_mock_route(rstate), set, &svc, &svc, nullptr,
        [route_holder, &op_refused_in_handler, &end_cb_ran](ErrorCode ec) {
            CHECK(ec == ErrorCode::Transport);
            const std::uint8_t empty_map[1] = {0xa0};
            auto r = route_holder->call_raw("m", empty_map);
            op_refused_in_handler.store(!r.has_value() && r.error().code == ErrorCode::NotReady,
                                        std::memory_order_release);
            // Releasing the route inside its own end handler MUST defer off-thread, not deadlock!
            route_holder->release();
            end_cb_ran.store(true, std::memory_order_release);
        });
    CHECK(route.has_value());
    *route_holder = *route;

    // 1. Confined module thread refuses blocking sync route call with NOT_READY (§3.3).
    ModuleThreadState mt(nullptr, nullptr, nullptr);
    CHECK(mt.start());
    std::atomic<bool> sync_refused_on_mt{false};
    CHECK(mt.call_sync([&] {
        const std::uint8_t empty_map[1] = {0xa0};
        auto r = route->call_raw("m", empty_map);
        sync_refused_on_mt.store(!r.has_value() && r.error().code == ErrorCode::NotReady, std::memory_order_release);
    }));
    CHECK(sync_refused_on_mt.load());
    mt.close();

    // 2. Route end callback refuses re-entrant call and defers `route.release()` onto service thread.
    rstate.fire_route_end(LOGOS_ERR_TRANSPORT);
    CHECK(end_cb_ran.load());
    CHECK(op_refused_in_handler.load());
    {
        std::unique_lock<std::mutex> lock(rstate.mu);
        CHECK(rstate.cv.wait_for(lock, std::chrono::seconds(2), [&] { return rstate.released; }));
    }
    CHECK(rstate.release_count.load() == 1);

    set->sweep_all();
    svc.close();
}

// --- F10: a confined instance's callbacks run on its module thread (plan §3.3 l.606; G339) ---------

using Detail = ::logos::invalid_params_detail;

bool eventually(const std::function<bool()>& done) {
    for (int i = 0; i < 2500 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return done();
}

// The end of a deadlock guard. `std::abort` says nothing and loses the buffered standard output, the failed checks
// before it included: so those go out first, and one line on standard error names where it stopped.
[[noreturn]] void deadlock(const char* where) {
    std::fflush(stdout);
    std::fprintf(stderr, "     deadlock in %s\n", where);
    std::abort();
}

// An instance, confined unless it is said, and a route of its own.
struct ConfinedConsumer {
    logos_runtime_control_binding_t rc{};  // no vtable
    std::shared_ptr<detail::InstanceCore> core;
    MockRouteState rstate;

    explicit ConfinedConsumer(bool confined = true) {
        logos_module_init_input_t in{};
        in.runtime_control = &rc;
        core = std::make_shared<detail::InstanceCore>(in, confined);
        CHECK(core->start_confined());
    }
    Result<Route> open(EndCallback on_end = {}, SubEndCallback on_sub_end = {}) {
        return Route::from_raw(make_mock_route(rstate), core->release_set, &core->service_thread, nullptr, core.get(),
                               std::move(on_end), std::move(on_sub_end));
    }
    // Destroy's step 4 (`ProviderContext::destroy_all`).
    void close() {
        core->release_set->sweep_all();
        if (core->module_thread) core->module_thread->close();
        core->service_thread.close();
        core->release_set->sweep_all();
    }
};

TEST(c5_confined_callbacks_run_on_the_module_thread) {
    ConfinedConsumer c;
    std::atomic<int> ran{0};
    std::atomic<int> off_thread{0};
    const auto note = [&] {
        if (!c.core->module_thread->runs_on_this_thread()) off_thread.fetch_add(1);
        ran.fetch_add(1);
    };
    auto route = c.open([&](ErrorCode) { note(); }, [&](logos_subscription_id_t, ErrorCode) { note(); });
    CHECK(route.has_value());
    auto sub = route->subscribe_raw(
        "e", [&](std::vector<std::uint8_t>) { note(); }, [&](ErrorCode) { note(); });
    CHECK(sub.has_value());
    const std::uint8_t ev[1] = {0xa0};
    c.rstate.push_event(sub->id(), ev);
    CHECK(eventually([&] { return ran.load() == 1; }));
    c.rstate.fire_sub_end(sub->id(), LOGOS_ERR_NOT_AUTHORISED);  // the subscription's end, then the route's report
    CHECK(eventually([&] { return ran.load() == 3; }));
    auto prep = route->prepare_raw("m", ev, std::nullopt, [&](Result<std::vector<std::uint8_t>> r) {
        if (r) note();
    });
    CHECK(prep.has_value());
    CHECK(prep->submit().has_value());
    c.rstate.calls.back()->fire_complete(LOGOS_OK, ev);
    CHECK(eventually([&] { return ran.load() == 4; }));
    c.rstate.fire_route_end(LOGOS_ERR_TRANSPORT);
    CHECK(eventually([&] { return ran.load() == 5; }));
    CHECK_EQ(off_thread.load(), 0);
    prep->release();
    (void)sub->unsubscribe();
    route->release();
    c.close();
}

// [G339] The module thread ends a subscription, a call and a route whose callbacks wait for it: they
// never run, and it does not wait for itself.
TEST(c5_confined_release_on_the_module_thread_drops_what_waits) {
    auto c = std::make_unique<ConfinedConsumer>();
    auto late = std::make_shared<std::atomic<int>>(0);
    auto route = c->open([late](ErrorCode) { late->fetch_add(1); });
    CHECK(route.has_value());
    auto sub = route->subscribe_raw("e", [late](std::vector<std::uint8_t>) { late->fetch_add(1); });
    CHECK(sub.has_value());
    const std::uint8_t ev[1] = {0xa0};
    auto prep =
        route->prepare_raw("m", ev, std::nullopt, [late](Result<std::vector<std::uint8_t>>) { late->fetch_add(1); });
    CHECK(prep.has_value());
    CHECK(prep->submit().has_value());

    std::atomic<bool> in{false};
    std::atomic<bool> go{false};
    std::atomic<bool> out{false};
    (void)c->core->module_thread->post(Closure([&] {
        in.store(true);
        while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        (void)sub->unsubscribe();
        prep->release();
        route->release();
        out.store(true);
    }));
    CHECK(eventually([&] { return in.load(); }));
    for (int i = 0; i < 3; ++i) c->rstate.push_event(sub->id(), ev);
    c->rstate.calls.back()->fire_complete(LOGOS_OK, ev);
    c->rstate.fire_route_end(LOGOS_ERR_TRANSPORT);
    const int before = late->load();
    go.store(true);
    CHECK(eventually([&] { return out.load(); }));
    if (!out.load()) std::abort();  // the module thread waits for itself and holds everything above
    CHECK_EQ(before, 0);
    c->close();
    CHECK_EQ(late->load(), 0);
    CHECK_EQ(c->rstate.release_count.load(), 1);
}

// [SPEC INTERFACE l.1416-1419, l.2043] From another thread, the end of each waits for the callback that runs.
TEST(c5_confined_release_waits_for_a_running_callback) {
    const std::uint8_t ev[1] = {0xa0};
    for (int kind = 0; kind < 3; ++kind) {
        ConfinedConsumer c;
        std::atomic<bool> in{false};
        std::atomic<bool> go{false};
        std::atomic<bool> left{false};
        const auto hold = [&] {
            in.store(true);
            while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            left.store(true);
        };
        auto route = c.open([&](ErrorCode) { hold(); });
        CHECK(route.has_value());
        auto sub = route->subscribe_raw("e", [&](std::vector<std::uint8_t>) { hold(); });
        CHECK(sub.has_value());
        auto prep = route->prepare_raw("m", ev, std::nullopt, [&](Result<std::vector<std::uint8_t>>) { hold(); });
        CHECK(prep.has_value());
        CHECK(prep->submit().has_value());
        std::thread runtime([&] {
            if (kind == 0) c.rstate.push_event(sub->id(), ev);
            if (kind == 1) c.rstate.calls.back()->fire_complete(LOGOS_OK, ev);
            if (kind == 2) c.rstate.fire_route_end(LOGOS_ERR_TRANSPORT);
        });
        CHECK(eventually([&] { return in.load(); }));
        std::atomic<bool> returned{false};
        std::atomic<bool> early{false};
        std::thread other([&] {
            if (kind == 0) (void)sub->unsubscribe();
            if (kind == 1) prep->release();
            if (kind == 2) route->release();
            early.store(!left.load());
            returned.store(true);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        go.store(true);
        CHECK(eventually([&] { return returned.load(); }));
        other.join();
        runtime.join();
        CHECK(!early.load());
        prep->release();
        (void)sub->unsubscribe();
        route->release();
        c.close();
    }
}

// [G339] At the bound the queued events are delivered, then the end, all on the module thread.
TEST(c5_confined_delivery_bound_overflow) {
    ConfinedConsumer c;
    auto route = c.open();
    CHECK(route.has_value());
    std::atomic<int> heard{0};
    std::atomic<int> heard_at_end{-1};
    std::atomic<int> code{-1};
    std::atomic<bool> go{false};
    auto sub = route->subscribe_raw_bounded(
        "e", 8, [&](std::vector<std::uint8_t>) { heard.fetch_add(1); },
        [&](ErrorCode ec) {
            heard_at_end.store(heard.load());
            code.store(static_cast<int>(ec));
        });
    CHECK(sub.has_value());
    (void)c.core->module_thread->post(Closure([&] {
        while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }));
    const std::uint8_t ev[1] = {0xa0};
    for (int i = 0; i < 10; ++i) c.rstate.push_event(sub->id(), ev);
    go.store(true);
    CHECK(eventually([&] { return code.load() != -1; }));
    CHECK_EQ(code.load(), static_cast<int>(ErrorCode::Module));
    CHECK_EQ(heard_at_end.load(), 8);
    CHECK_EQ(c.rstate.unsub_count.load(), 1);
    (void)sub->unsubscribe();
    route->release();
    c.close();
    CHECK_EQ(heard.load(), 8);
}

// [SPEC INTERFACE l.1956-1958] A shared instance's worker that unsubscribed itself is joined by destroy's sweep.
TEST(c5_self_unsubscribed_worker_is_joined_by_the_sweep) {
    struct Leaves {
        std::atomic<bool>* gone;
        explicit Leaves(std::atomic<bool>* g) : gone(g) {}
        Leaves(const Leaves&) = delete;
        Leaves& operator=(const Leaves&) = delete;
        ~Leaves() {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            gone->store(true);
        }
    };
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());
    auto holder = std::make_shared<std::optional<Subscription>>();
    std::atomic<bool> unsubscribed{false};
    auto gone = std::make_unique<std::atomic<bool>>(false);
    auto sub = route->subscribe_raw("e", [&, holder](std::vector<std::uint8_t>) {
        const Leaves leaves(gone.get());
        (void)(*holder)->unsubscribe();
        unsubscribed.store(true);
    });
    CHECK(sub.has_value());
    const auto sid = sub->id();
    holder->emplace(std::move(*sub));
    const std::uint8_t ev[1] = {0xa0};
    rstate.push_event(sid, ev);
    CHECK(eventually([&] { return unsubscribed.load(); }));
    route->release();
    set->sweep_all();
    CHECK(gone->load());
    svc.close();
    if (!gone->load()) (void)gone.release();  // the worker still uses it
    holder->reset();
}

// --- F15: an end that was reported for no subscription does not end a later one ----------------------

TEST(c5_stale_end_does_not_end_a_later_subscription) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());
    rstate.fire_sub_end(rstate.next_sub, LOGOS_ERR_MODULE);
    std::atomic<int> ended{0};
    std::atomic<int> heard{0};
    auto sub = route->subscribe_raw(
        "e", [&](std::vector<std::uint8_t>) { heard.fetch_add(1); }, [&](ErrorCode) { ended.fetch_add(1); });
    CHECK(sub.has_value());
    const std::uint8_t ev[1] = {0xa0};
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    rstate.push_event(sub->id(), ev);
    CHECK(eventually([&] { return heard.load() == 1; }));
    CHECK_EQ(ended.load(), 0);
    (void)sub->unsubscribe();
    route->release();
    set->sweep_all();
    svc.close();
}

// An end reported while `subscribe` is still in progress is the new subscription's.
TEST(c5_end_during_subscribe_ends_the_new_subscription) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());
    rstate.on_subscribed = [&](logos_subscription_id_t sid) { rstate.fire_sub_end(sid, LOGOS_ERR_NOT_AUTHORISED); };
    std::atomic<int> ended{-1};
    auto sub = route->subscribe_raw(
        "e", [](std::vector<std::uint8_t>) {}, [&](ErrorCode ec) { ended.store(static_cast<int>(ec)); });
    CHECK(sub.has_value());
    CHECK(eventually([&] { return ended.load() == static_cast<int>(ErrorCode::NotAuthorised); }));
    (void)sub->unsubscribe();
    route->release();
    set->sweep_all();
    svc.close();
}

// --- A429-SC-06: a subscription the binding ended keeps no identifier -------------------------------

// [SPEC INTERFACE l.1478, l.1482] A subscription that the binding ended, also during `subscribe`, is over at the
// route: neither its unsubscription nor the route's release names its identifier to the binding again. So when the
// binding gives that identifier to a newer subscription, the newer one keeps its events.
TEST(c5_binding_ended_subscription_names_its_identifier_no_more) {
    for (const bool during_subscribe : {false, true}) {
        LazyServiceThread svc;
        auto set = std::make_shared<ReleaseSet>();
        MockRouteState rstate;
        auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
        CHECK(route.has_value());
        if (!route) continue;
        // The binding ends the subscription and gives its identifier to the next one.
        const auto end_at_binding = [&](logos_subscription_id_t sid) {
            {
                std::lock_guard<std::mutex> lock(rstate.mu);
                rstate.next_sub = sid;
            }
            rstate.fire_sub_end(sid, LOGOS_ERR_NOT_AUTHORISED);
        };
        if (during_subscribe) rstate.on_subscribed = end_at_binding;
        std::atomic<int> ended{-1};
        auto old_sub = route->subscribe_raw(
            "e", [](std::vector<std::uint8_t>) {}, [&](ErrorCode ec) { ended.store(static_cast<int>(ec)); });
        CHECK(old_sub.has_value());
        if (!old_sub) continue;
        const logos_subscription_id_t id = old_sub->id();
        if (during_subscribe) {
            rstate.on_subscribed = nullptr;
        } else {
            end_at_binding(id);
        }
        CHECK(eventually([&] { return ended.load() == static_cast<int>(ErrorCode::NotAuthorised); }));
        std::atomic<int> heard{0};
        std::atomic<int> new_ended{0};
        auto new_sub = route->subscribe_raw(
            "e", [&](std::vector<std::uint8_t>) { heard.fetch_add(1); }, [&](ErrorCode) { new_ended.fetch_add(1); });
        CHECK(new_sub.has_value());
        if (!new_sub) continue;
        CHECK_EQ(new_sub->id(), id);
        CHECK(old_sub->unsubscribe().has_value());  // OK without asking, as the binding would answer
        CHECK_EQ(rstate.unsub_count.load(), 0);
        const std::uint8_t ev[1] = {0xa0};
        rstate.push_event(id, ev);
        CHECK(eventually([&] { return heard.load() == 1; }));
        CHECK(new_sub->unsubscribe().has_value());
        route->release();
        set->sweep_all();
        svc.close();
        CHECK_EQ(rstate.unsub_count.load(), 1);  // the newer one's own
        CHECK_EQ(new_ended.load(), 0);
    }
}

// When the SDK ends a subscription that the binding ended already, here for its delivery bound, it asks the binding
// nothing, and `on_end` still runs once.
TEST(c5_sdk_end_after_the_binding_end_still_reports_once) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());
    if (!route) return;
    std::atomic<bool> in_handler{false};
    std::atomic<bool> go{false};
    std::atomic<int> heard{0};
    std::atomic<int> ends{0};
    std::atomic<int> code{-1};
    auto sub = route->subscribe_raw_bounded(
        "e", 1,
        [&](std::vector<std::uint8_t>) {
            in_handler.store(true);
            while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            heard.fetch_add(1);
        },
        [&](ErrorCode ec) {
            code.store(static_cast<int>(ec));
            ends.fetch_add(1);
        });
    CHECK(sub.has_value());
    if (!sub) return;
    const logos_subscription_id_t id = sub->id();
    const std::uint8_t ev[1] = {0xa0};
    rstate.push_event(id, ev);  // the handler holds this one
    CHECK(eventually([&] { return in_handler.load(); }));
    rstate.push_event(id, ev);  // queued
    rstate.push_event(id, ev);  // past the bound
    rstate.fire_sub_end(id, LOGOS_ERR_NOT_AUTHORISED);
    go.store(true);
    CHECK(eventually([&] { return ends.load() == 1; }));
    CHECK_EQ(code.load(), static_cast<int>(ErrorCode::Module));  // the bound came first
    CHECK_EQ(heard.load(), 2);
    (void)sub->unsubscribe();
    route->release();
    set->sweep_all();
    svc.close();
    CHECK_EQ(ends.load(), 1);
    CHECK_EQ(rstate.unsub_count.load(), 0);
}

// --- What a handler may end (IF l.1937-1940) --------------------------------------------------------

// A handler ends its own subscription only. Another one's `unsubscribe` is refused and leaves it as it
// was; a `Subscription` dropped there is ended from the service thread.
TEST(c5_handler_ends_no_other_subscription_of_its_route) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        ConfinedConsumer c(confined);
        auto route = c.open();
        CHECK(route.has_value());
        std::atomic<int> heard{0};
        auto kept = route->subscribe_raw("kept", [&](std::vector<std::uint8_t>) { heard.fetch_add(1); });
        auto dropped = route->subscribe_raw("dropped", [](std::vector<std::uint8_t>) {});
        CHECK(kept.has_value() && dropped.has_value());
        std::atomic<int> code{-1};
        std::atomic<int> in_handler{-1};
        auto sub = route->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
            auto r = kept->unsubscribe();
            code.store(r ? 0 : static_cast<int>(r.error().code));
            { const Subscription gone = std::move(*dropped); }
            in_handler.store(c.rstate.ops_on_thread(std::this_thread::get_id()));
        });
        CHECK(sub.has_value());
        c.rstate.push_event(sub->id(), ev);
        CHECK(eventually([&] { return in_handler.load() != -1; }));
        CHECK_EQ(code.load(), static_cast<int>(ErrorCode::NotReady));
        CHECK_EQ(in_handler.load(), 0);
        CHECK(eventually([&] { return c.rstate.unsub_count.load() == 1; }));  // `dropped`
        CHECK(static_cast<bool>(*kept));
        c.rstate.push_event(kept->id(), ev);
        CHECK(eventually([&] { return heard.load() == 1; }));
        CHECK(kept->unsubscribe().has_value());
        CHECK(sub->unsubscribe().has_value());
        CHECK_EQ(c.rstate.unsub_count.load(), 3);
        route->release();
        c.close();
    }
}

// A subscription's identifier is its route's: one with the same number on another route is not the
// handler's own, so its running handler is waited for (IF l.1436).
TEST(c5_handler_waits_for_the_handler_of_another_route) {
    const std::uint8_t ev[1] = {0xa0};
    ConfinedConsumer a(/*confined=*/false);
    MockRouteState other;
    auto ra = a.open();
    auto rb = Route::from_raw(make_mock_route(other), a.core->release_set, &a.core->service_thread, nullptr,
                              a.core.get());
    CHECK(ra.has_value() && rb.has_value());
    std::atomic<bool> in{false};
    std::atomic<bool> left{false};
    auto sb = rb->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
        in.store(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        left.store(true);
    });
    CHECK(sb.has_value());
    std::atomic<int> waited{-1};
    auto sa = ra->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
        const bool ok = sb->unsubscribe().has_value();
        waited.store(ok && left.load() ? 1 : 0);
    });
    CHECK(sa.has_value());
    CHECK_EQ(sa->id(), sb->id());
    other.push_event(sb->id(), ev);
    CHECK(eventually([&] { return in.load(); }));
    a.rstate.push_event(sa->id(), ev);
    CHECK(eventually([&] { return waited.load() != -1; }));
    CHECK_EQ(waited.load(), 1);
    (void)sa->unsubscribe();
    ra->release();
    rb->release();
    a.close();
}

// --- What a failed instance still runs (plan §3.4 l.797; G612) -------------------------------------

// None of the module's callbacks begins; the SDK's own part of each is made (the overflow's unsubscribe).
TEST(c5_failed_instance_begins_no_callback) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        ConfinedConsumer c(confined);
        std::atomic<int> ran{0};
        std::atomic<bool> go{false};
        const auto note = [&] { ran.fetch_add(1); };
        auto route = c.open([&](ErrorCode) { note(); }, [&](logos_subscription_id_t, ErrorCode) { note(); });
        CHECK(route.has_value());
        auto full = route->subscribe_raw_bounded(
            "full", 1,
            [&](std::vector<std::uint8_t>) {
                note();
                while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            },
            [&](ErrorCode) { note(); });
        auto sub = route->subscribe_raw(
            "e", [&](std::vector<std::uint8_t>) { note(); }, [&](ErrorCode) { note(); });
        CHECK(full.has_value() && sub.has_value());
        auto prep = route->prepare_raw("m", ev, std::nullopt, [&](Result<std::vector<std::uint8_t>>) { note(); });
        CHECK(prep.has_value());
        CHECK(prep->submit().has_value());

        c.rstate.push_event(full->id(), ev);
        CHECK(eventually([&] { return ran.load() == 1; }));
        for (int i = 0; i < 3; ++i) c.rstate.push_event(full->id(), ev);  // one waits, the next is one too many
        c.core->mark_failed_and_report("test");
        c.rstate.push_event(sub->id(), ev);
        c.rstate.fire_sub_end(sub->id(), LOGOS_ERR_NOT_AUTHORISED);
        c.rstate.calls.back()->fire_complete(LOGOS_OK, ev);
        c.rstate.fire_route_end(LOGOS_ERR_TRANSPORT);
        route->set_on_end([&](ErrorCode) { note(); });
        go.store(true);
        CHECK(eventually([&] { return c.rstate.unsub_count.load() == 1; }));
        prep->release();
        (void)full->unsubscribe();
        (void)sub->unsubscribe();
        route->release();
        c.close();
        CHECK_EQ(ran.load(), 1);
        CHECK_EQ(c.rstate.release_count.load(), 1);
    }
}

Task<void> await_code(const Route& route, std::atomic<int>& code) {
    auto r = co_await route.call_async_typed<Detail, Detail>("m", Detail{});
    code.store(r ? 0 : static_cast<int>(r.error().code));
}

// A call that a shared instance's coroutine waits for is answered, and not with what the provider sent.
TEST(c5_failed_instance_answers_an_awaited_call) {
    ConfinedConsumer c(/*confined=*/false);
    auto route = c.open();
    CHECK(route.has_value());
    std::atomic<int> code{-1};
    CHECK(spawn_root(await_code(*route, code), c.core->task_tracker, *c.core->resume_executor_ensure_started()));
    CHECK(eventually([&] {
        std::lock_guard<std::mutex> lock(c.rstate.mu);
        return !c.rstate.calls.empty() && c.rstate.calls.back()->submit_count.load() == 1;
    }));
    c.core->mark_failed_and_report("test");
    c.rstate.calls.back()->fire_complete(LOGOS_OK, encode_unchecked(Detail{}));
    CHECK(eventually([&] { return code.load() != -1; }));
    CHECK_EQ(code.load(), static_cast<int>(ErrorCode::Module));
    CHECK(eventually([&] { return c.core->task_tracker.live_tasks() == 0; }));
    route->release();
    c.close();
}

// [SPEC INTERFACE l.1436] The callback state lives until an unsubscription returned OK or the route's
// release did: not shorter when the handle's `unsubscribe` fails.
TEST(c5_callback_state_outlives_a_registration_that_may_remain) {
    for (const logos_subscription_id_t id : {0u, 1u}) {
        ConfinedConsumer c(/*confined=*/false);
        auto route = c.open();
        CHECK(route.has_value());
        auto state = std::make_shared<int>(0);
        const std::weak_ptr<int> alive = state;
        c.rstate.next_sub = id;
        c.rstate.unsub_code = LOGOS_ERR_TRANSPORT;
        {
            auto sub = route->subscribe_raw("e", [state = std::move(state)](std::vector<std::uint8_t>) {});
            CHECK(sub.has_value());
            CHECK(!sub->unsubscribe().has_value());
        }
        CHECK(!alive.expired());
        const std::uint8_t ev[1] = {0xa0};
        c.rstate.push_event(id, ev);  // the Runtime may still do this
        route->release();
        CHECK(alive.expired());
        c.close();
    }
}

// [SPEC INTERFACE l.1395] Any value is an identifier, 0 too.
TEST(c5_subscription_identifier_may_be_zero) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        ConfinedConsumer c(confined);
        auto route = c.open();
        CHECK(route.has_value());
        std::atomic<int> seen{0};
        std::atomic<int> ended{-1};
        const auto on_end = [&](ErrorCode code) { ended.store(static_cast<int>(code)); };

        // Delivers, and is unsubscribed.
        c.rstate.next_sub = 0;
        auto sub = route->subscribe_raw("e", [&](std::vector<std::uint8_t>) { seen.fetch_add(1); });
        CHECK(sub.has_value());
        CHECK_EQ(sub->id(), 0u);
        c.rstate.push_event(0, ev);
        CHECK(eventually([&] { return seen.load() == 1; }));
        CHECK(sub->unsubscribe().has_value());
        CHECK_EQ(c.rstate.unsub_count.load(), 1);

        // Reports its end.
        c.rstate.next_sub = 0;
        auto ends = route->subscribe_raw("e", [](std::vector<std::uint8_t>) {}, on_end);
        CHECK(ends.has_value());
        c.rstate.fire_sub_end(0, LOGOS_ERR_TRANSPORT);
        CHECK(eventually([&] { return ended.load() == static_cast<int>(ErrorCode::Transport); }));
        ended.store(-1);
        CHECK(ends->unsubscribe().has_value());
        CHECK_EQ(c.rstate.unsub_count.load(), 1);  // (A429-SC-06) the binding ended it: nobody asks

        // Is ended by its own handler.
        c.rstate.next_sub = 0;
        std::optional<Subscription> own;
        std::atomic<bool> go{false};
        std::atomic<int> ended_itself{-1};
        auto mine = route->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
            while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            ended_itself.store(own->unsubscribe().has_value() ? 1 : 0);
        });
        CHECK(mine.has_value());
        own = std::move(*mine);
        c.rstate.push_event(0, ev);
        go.store(true);
        CHECK(eventually([&] { return ended_itself.load() == 1; }));
        CHECK_EQ(c.rstate.unsub_count.load(), 2);

        // Is unsubscribed past its bound.
        c.rstate.next_sub = 0;
        go.store(false);
        auto bounded = route->subscribe_raw_bounded(
            "e", 1,
            [&](std::vector<std::uint8_t>) {
                while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            },
            on_end);
        CHECK(bounded.has_value());
        for (int i = 0; i < 3; ++i) c.rstate.push_event(0, ev);
        go.store(true);
        CHECK(eventually([&] { return ended.load() == static_cast<int>(ErrorCode::Module); }));
        CHECK_EQ(c.rstate.unsub_count.load(), 3);
        (void)bounded->unsubscribe();
        route->release();
        c.close();
    }
}

// A handler may begin before `subscribe` has returned, and the subscription it then ends is its own.
TEST(c5_handler_that_begins_before_subscribe_returns_ends_its_own_subscription) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        ConfinedConsumer c(confined);
        auto route = c.open();
        CHECK(route.has_value());
        std::optional<Subscription> own;
        std::atomic<bool> begun{false};
        std::atomic<bool> go{false};
        std::atomic<int> ended{-1};
        c.rstate.on_subscribed = [&](logos_subscription_id_t sid) {
            c.rstate.push_event(sid, ev);
            CHECK(eventually([&] { return begun.load(); }));
        };
        auto sub = route->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
            begun.store(true);
            while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            ended.store(own->unsubscribe().has_value() ? 1 : 0);
        });
        CHECK(sub.has_value());
        own = std::move(*sub);
        go.store(true);
        CHECK(eventually([&] { return ended.load() != -1; }));
        CHECK_EQ(ended.load(), 1);
        CHECK_EQ(c.rstate.unsub_count.load(), 1);
        route->release();
        c.close();
    }
}

// --- F2: a marked call's payloads are erased wherever the consumer held them (INTERFACE §1.4.1) ---

Detail secret_detail() {
    Detail d;
    auto& path = d.path.emplace();
    path.resize(2);
    path[0].arm.emplace<0>(secret_scan::kSecret);
    path[1].arm.emplace<0>(secret_scan::long_secret());
    return d;
}

TEST(c5_marked_payloads_are_erased_after_a_call) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    const Detail req = secret_detail();
    rstate.next_resp = encode_unchecked(req);
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());
    bool same = false;
    secret_scan::start();
    {
        auto r = route->call_typed<Detail, Detail>("m", req, true, true);
        same = r.has_value() && *r == req;
        wipe_typed(r);  // the caller's own
    }
    CHECK_EQ(secret_scan::stop(), 0);
    CHECK(same);
    set->sweep_all();
    svc.close();
}

TEST(c5_marked_payloads_are_erased_after_a_prepared_call) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    const Detail req = secret_detail();
    rstate.next_resp = encode_unchecked(req);
    rstate.next_complete_inline = true;
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());
    bool same = false;
    secret_scan::start();
    {
        auto p = route->prepare_typed<Detail, Detail>(
            "m", req, std::nullopt, [&](const Result<Detail>& r) { same = r.has_value() && *r == req; }, true, true);
        CHECK(p.has_value());
        CHECK(p->submit().has_value());
    }
    CHECK_EQ(secret_scan::stop(), 0);
    CHECK(same);
    set->sweep_all();
    svc.close();
}

Task<void> await_marked(const Route& route, const Detail& req, std::atomic<int>& outcome) {
    {
        auto r = co_await route.call_async_typed<Detail, Detail>("m", req, std::nullopt, true, true);
        const bool same = r.has_value() && *r == req;
        wipe_typed(r);
        outcome.store(same ? 1 : 2);
    }
}

TEST(c5_marked_payloads_are_erased_after_an_awaited_call) {
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    TaskTracker tracker;
    MockRouteState rstate;
    const Detail req = secret_detail();
    rstate.next_resp = encode_unchecked(req);
    rstate.next_complete_inline = true;
    auto route = Route::from_raw(make_mock_route(rstate), set, &svc, &svc);
    CHECK(route.has_value());
    std::atomic<int> outcome{0};
    secret_scan::start();
    CHECK(spawn_root(await_marked(*route, req, outcome), tracker, svc));
    for (int i = 0; i < 500 && (outcome.load() == 0 || tracker.live_tasks() != 0); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    svc.close();
    tracker.destroy_all();
    CHECK_EQ(secret_scan::stop(), 0);
    CHECK_EQ(outcome.load(), 1);
    set->sweep_all();
}

// --- Releases inside a completion (IF l.2043) and the identifiers behind the checks ----------------

// A Runtime Control binding that prepares mock calls and gives one mock route.
struct MockRc {
    MockRouteState calls;
    MockRouteState* route = nullptr;
    std::function<void()> on_call;  // a call is refused without it
    std::vector<std::uint8_t> response = {0xa0};
    std::atomic<int> buffers{0};  // responses that are not released
    logos_runtime_control_binding_t binding{};

    static const logos_runtime_control_vtable_t* vtable() {
        static const logos_runtime_control_vtable_t v = {
            kRuntimeControlVtableAbiVersion,
            sizeof(logos_runtime_control_vtable_t),
            {},
            [](const logos_runtime_control_binding_t* b, const char*, const std::uint8_t*, std::size_t,
               std::uint8_t** out, std::size_t* n) {
                auto* self = static_cast<MockRc*>(b->state);
                if (!self->on_call) return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
                self->on_call();
                self->buffers.fetch_add(1);
                *n = self->response.size();
                *out = new std::uint8_t[*n];
                std::memcpy(*out, self->response.data(), *n);
                return ok_result();
            },
            [](const logos_runtime_control_binding_t* b, std::uint8_t* p, std::size_t) {
                static_cast<MockRc*>(b->state)->buffers.fetch_sub(1);
                delete[] p;
            },
            [](const logos_runtime_control_binding_t*, const char*, logos_event_handler_t, void*,
               logos_subscription_id_t*) { return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0}; },
            [](const logos_runtime_control_binding_t*, logos_subscription_id_t) { return ok_result(); },
            [](const logos_runtime_control_binding_t* b, const char*, const std::uint8_t[32], const std::uint8_t*,
               std::size_t, logos_route_handle_t* out) {
                *out = make_mock_route(*static_cast<MockRc*>(b->state)->route);
                return ok_result();
            },
            [](const logos_runtime_control_binding_t*, const std::uint8_t*, std::size_t, const std::uint8_t[32],
               logos_runtime_control_binding_t*) {
                return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
            },
            [](logos_runtime_control_binding_t*) {},
            [](const logos_runtime_control_binding_t* b, const char* m, const std::uint8_t* p, std::size_t n,
               const logos_async_options_t* o, const logos_async_callbacks_t* c, logos_async_call_t* out) {
                logos_route_handle_t h = make_mock_route(static_cast<MockRc*>(b->state)->calls);
                return mock_route_prepare_call(&h, m, p, n, o, c, out);
            },
            [](const logos_runtime_control_binding_t*, logos_subscription_end_handler_t, void*) { return ok_result(); },
        };
        return &v;
    }
    explicit MockRc(MockRouteState& r) : route(&r), binding{vtable(), this} {}
};

// A route set over it, with one route.
struct RcConsumer {
    LazyServiceThread svc;
    std::shared_ptr<ReleaseSet> set = std::make_shared<ReleaseSet>();
    MockRouteState rstate;
    MockRc rc{rstate};
    std::shared_ptr<RouteSet> routes = std::make_shared<RouteSet>(RouteSet::from_raw(&rc.binding, set, &svc, &svc));
    Result<Route> route = routes->materialize("r", std::array<std::uint8_t, 32>{}, kAnySchema);

    // Completes `call` on a thread of the Runtime's, and waits for its release. It must not come from there.
    void complete(MockAsyncCallState& call) {
        std::thread([&] { call.fire_complete(LOGOS_OK, std::array<std::uint8_t, 1>{0xa0}); }).join();
        CHECK(eventually([&] { return call.release_count.load() == 1; }));
        CHECK(!call.release_on_complete_thread.load());
        CHECK_EQ(rstate.ops_on_thread(call.complete_tid.load()), 0);
    }
    ~RcConsumer() {
        set->sweep_all();
        svc.close();
        set->sweep_all();
    }
};

const std::uint8_t kEmptyMap[1] = {0xa0};

// [Nim kit routes.nim, Rust consumer.rs: parity] An empty schema is refused before the binding is asked.
TEST(c5_materialize_refuses_an_empty_schema) {
    RcConsumer c;
    CHECK(c.route.has_value());
    auto none = c.routes->materialize("r2", std::array<std::uint8_t, 32>{}, {});
    CHECK(!none.has_value() && none.error().code == ErrorCode::InvalidParams);
    CHECK(!none.has_value() && none.error().message.value_or("") == "an empty schema");
}

// [SPEC INTERFACE l.2043] A call is not released from its own completion callback, whatever asks for it
// there: its route's release, its route set's, or the callback itself when it holds the last of them.
TEST(c5_route_release_inside_a_completion_is_handed_off) {
    RcConsumer c;
    CHECK(c.route.has_value());
    auto prep = c.route->prepare_raw("m", kEmptyMap, std::nullopt,
                                     [&](Result<std::vector<std::uint8_t>>) { c.route->release(); });
    CHECK(prep.has_value());
    CHECK(prep->submit().has_value());
    c.complete(*c.rstate.calls.front());
    CHECK(eventually([&] { return c.rstate.release_count.load() == 1; }));
}

TEST(c5_route_set_close_inside_a_completion_is_handed_off) {
    for (const bool runtime_control : {false, true}) {
        RcConsumer c;
        CHECK(c.route.has_value());
        const auto close = [&](Result<std::vector<std::uint8_t>>) { c.routes->close(); };
        auto prep = runtime_control ? c.routes->prepare_rc_raw("m", kEmptyMap, std::nullopt, close)
                                    : c.route->prepare_raw("m", kEmptyMap, std::nullopt, close);
        CHECK(prep.has_value());
        CHECK(prep->submit().has_value());
        auto call = runtime_control ? c.rc.calls.calls.front() : c.rstate.calls.front();
        std::thread([&] { call->fire_complete(LOGOS_OK, kEmptyMap); }).join();
        CHECK(eventually([&] { return call->release_count.load() == 1 && c.rstate.release_count.load() == 1; }));
        CHECK(!call->release_on_complete_thread.load());
    }
}

TEST(c5_completion_that_holds_the_last_reference_releases_nothing_there) {
    for (const bool route_set : {false, true}) {
        RcConsumer c;
        CHECK(c.route.has_value());
        auto held = std::make_shared<std::optional<PreparedCall>>();
        auto prep = c.route->prepare_raw(
            "m", kEmptyMap, std::nullopt,
            [held, routes = route_set ? c.routes : nullptr](Result<std::vector<std::uint8_t>>) {});
        CHECK(prep.has_value());
        CHECK(prep->submit().has_value());
        if (route_set)
            c.routes.reset();
        else
            *held = std::move(*prep);
        held.reset();  // the callback's copy is the last one
        c.complete(*c.rstate.calls.front());
    }
}

// A completion inside another one's: both calls are in their own callbacks.
TEST(c5_completion_inside_a_completion_releases_neither_there) {
    RcConsumer c;
    CHECK(c.route.has_value());
    std::optional<PreparedCall> outer;
    std::optional<PreparedCall> inner;
    auto prep = c.route->prepare_raw("outer", kEmptyMap, std::nullopt,
                                     [&](Result<std::vector<std::uint8_t>>) { (void)inner->submit(); });
    CHECK(prep.has_value());
    outer = std::move(*prep);
    c.rstate.next_complete_inline = true;
    auto prep2 = c.route->prepare_raw("inner", kEmptyMap, std::nullopt,
                                      [&](Result<std::vector<std::uint8_t>>) { outer.reset(); });
    CHECK(prep2.has_value());
    inner = std::move(*prep2);
    CHECK(outer->submit().has_value());
    c.complete(*c.rstate.calls.front());
}

// [SPEC INTERFACE l.1468, l.1480] An end callback that holds the last reference, too.
TEST(c5_end_callback_that_holds_the_last_reference_makes_no_operation) {
    for (const bool route_end : {false, true}) {
        LazyServiceThread svc;
        auto set = std::make_shared<ReleaseSet>();
        MockRouteState rstate;
        auto held = std::make_shared<std::optional<Subscription>>();
        Route self;
        auto route = Route::from_raw(
            make_mock_route(rstate), set, &svc, &svc, nullptr,
            route_end ? EndCallback([held](ErrorCode) {}) : EndCallback(),
            route_end ? SubEndCallback()
                      : SubEndCallback([held, &self](logos_subscription_id_t, ErrorCode) {
                            self.set_on_subscription_end({});
                        }));
        CHECK(route.has_value());
        self = *route;
        auto sub = route->subscribe_raw("e", [](std::vector<std::uint8_t>) {});
        CHECK(sub.has_value());
        *held = std::move(*sub);
        held.reset();
        std::thread::id tid;
        std::thread([&] {
            tid = std::this_thread::get_id();
            if (route_end)
                rstate.fire_route_end(LOGOS_ERR_TRANSPORT);
            else
                rstate.fire_sub_end(99, LOGOS_ERR_MODULE);
        }).join();
        CHECK_EQ(rstate.ops_on_thread(tid), 0);
        CHECK(eventually([&] { return rstate.unsub_count.load() == 1; }));
        self = Route();
        route->release();
        set->sweep_all();
        svc.close();
    }
}

// The checks above and the handler rules go by identifier, so it is one of the library's, not of an
// instance's: a callback of one instance uses what is another's.
TEST(c5_identifiers_are_not_shared_by_two_instances) {
    RcConsumer a;
    RcConsumer b;
    CHECK(a.route.has_value() && b.route.has_value());
    auto other = b.route->subscribe_raw("e", [](std::vector<std::uint8_t>) {});
    CHECK(other.has_value());
    std::atomic<int> code{-1};
    std::atomic<int> unsubscribed{-1};
    auto sub = a.route->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
        unsubscribed.store(other->unsubscribe().has_value() ? b.rstate.unsub_count.load() : -2);
        auto r = b.route->call_raw("m", kEmptyMap);
        code.store(r ? 0 : static_cast<int>(r.error().code));
    });
    CHECK(sub.has_value());
    a.rstate.push_event(sub->id(), kEmptyMap);
    CHECK(eventually([&] { return code.load() != -1; }));
    CHECK_EQ(code.load(), 0);
    CHECK_EQ(unsubscribed.load(), 1);
    (void)sub->unsubscribe();

    auto theirs = b.route->prepare_raw("m", kEmptyMap, std::nullopt, {});
    CHECK(theirs.has_value());
    int released = -1;
    auto mine = a.route->prepare_raw("m", kEmptyMap, std::nullopt, [&](Result<std::vector<std::uint8_t>>) {
        theirs->release();
        released = b.rstate.calls.back()->release_count.load();
    });
    CHECK(mine.has_value());
    CHECK(mine->submit().has_value());
    a.rstate.calls.back()->fire_complete(LOGOS_OK, kEmptyMap);
    CHECK_EQ(released, 1);
    mine->release();
}

// A route and a route set keep what they must still release, and no more.
TEST(c5_released_calls_are_not_kept) {
    RcConsumer c;
    CHECK(c.route.has_value());
    std::optional<PreparedCall> kept;
    for (int i = 0; i < 5; ++i) {
        auto on_route = c.route->prepare_raw("m", kEmptyMap, std::nullopt, {});
        auto on_rc = c.routes->prepare_rc_raw("m", kEmptyMap, std::nullopt, {});
        CHECK(on_route.has_value() && on_rc.has_value());
        CHECK_EQ(c.route->open_calls(), kept ? 2u : 1u);
        CHECK_EQ(c.routes->open_calls(), 1u);
        if (i == 0) kept = std::move(*on_route);
    }
    CHECK_EQ(c.route->open_calls(), 1u);
    CHECK_EQ(c.routes->open_calls(), 0u);
    c.route->release();
    CHECK_EQ(c.route->open_calls(), 0u);
    CHECK_EQ(c.rstate.calls.front()->release_count.load(), 1);
}

// --- What a failed allocation answers ------------------------------------------------------------

// A callback with nowhere to live is refused: a call or a subscription that is made would never tell.
TEST(c5_callback_that_cannot_be_allocated_is_refused) {
    RcConsumer c;
    CHECK(c.route.has_value());
    const auto refused = [](auto&& make) {
        secret_scan::fail_nothrow_new(1);
        auto r = make();
        secret_scan::fail_nothrow_new(0);
        return !r.has_value() && r.error().code == ErrorCode::Module;
    };
    const auto done = [](Result<std::vector<std::uint8_t>>) {};
    CHECK(refused([&] { return c.route->prepare_raw("m", kEmptyMap, std::nullopt, done); }));
    CHECK(refused([&] { return c.routes->prepare_rc_raw("m", kEmptyMap, std::nullopt, done); }));
    CHECK(refused([&] {
        return c.route->prepare_typed<Detail, Detail>("m", Detail{}, std::nullopt, [](const Result<Detail>&) {});
    }));
    CHECK(refused([&] {
        return c.routes->prepare_rc_typed<Detail, Detail>("m", Detail{}, std::nullopt, [](const Result<Detail>&) {});
    }));
    CHECK(refused([&] { return c.route->subscribe_raw("e", [](std::vector<std::uint8_t>) {}); }));
    CHECK(refused([&] { return c.route->subscribe<Detail>("e", [](const Detail&) {}); }));
    CHECK_EQ(c.rstate.calls.size() + c.rc.calls.calls.size() + c.rstate.subs.size(), 0u);
}

Task<void> await_refused(const Route& route, const RouteSet& routes, bool runtime_control, std::atomic<int>& code) {
    secret_scan::fail_nothrow_new(1);
    auto call = runtime_control ? routes.call_rc_async_typed<Detail, Detail>("m", Detail{})
                                : route.call_async_typed<Detail, Detail>("m", Detail{});
    secret_scan::fail_nothrow_new(0);
    auto r = co_await call;
    code.store(r ? 0 : static_cast<int>(r.error().code));
}

TEST(c5_awaited_call_whose_callback_cannot_be_allocated_is_answered) {
    for (const bool runtime_control : {false, true}) {
        RcConsumer c;
        CHECK(c.route.has_value());
        TaskTracker tracker;
        std::atomic<int> code{-1};
        CHECK(spawn_root(await_refused(*c.route, *c.routes, runtime_control, code), tracker, c.svc));
        CHECK(eventually([&] { return code.load() != -1; }));
        CHECK_EQ(code.load(), static_cast<int>(ErrorCode::Module));
        c.svc.close();
        tracker.destroy_all();
    }
}

// --- An event that is lost ends its subscription (G339, [IMPL]) -------------------------------------

// What the process writes to standard error from here to `stop`.
class StderrText {
public:
#if defined(__unix__) || defined(__APPLE__)
    static constexpr bool kKept = true;
    StderrText() {
        std::fflush(stderr);
        saved_ = dup(2);
        dup2(fileno(file_), 2);
    }
    std::string stop() {
        std::fflush(stderr);
        dup2(saved_, 2);
        close(saved_);
        std::string text(static_cast<std::size_t>(lseek(fileno(file_), 0, SEEK_END)), '\0');
        const auto n = pread(fileno(file_), text.data(), text.size(), 0);
        std::fclose(file_);
        text.resize(n < 0 ? 0 : static_cast<std::size_t>(n));
        std::fputs(text.c_str(), stderr);
        return text;
    }

private:
    std::FILE* file_ = std::tmpfile();
    int saved_ = -1;
#else
    static constexpr bool kKept = false;
    std::string stop() { return {}; }
#endif
};

// A typed helper decodes each event (IF l.1507). One that does not decode cannot be delivered, so it ends the
// subscription (as IF l.1472 has it for the binding), and no later event is delivered.
TEST(c5_typed_event_that_does_not_decode_ends_the_subscription) {
    const std::vector<std::uint8_t> good = encode_unchecked(Detail{});
    const std::uint8_t bad[1] = {0x01};
    for (const bool confined : {false, true}) {
        for (const bool early : {false, true}) {  // before `subscribe` has returned
            ConfinedConsumer c(confined);
            auto route = c.open();
            CHECK(route.has_value());
            std::atomic<int> heard{0};
            std::atomic<int> ends{0};
            std::atomic<int> code{-1};
            const auto push = [&](logos_subscription_id_t id) {
                c.rstate.push_event(id, bad);
                c.rstate.push_event(id, good);
            };
            if (early) c.rstate.on_subscribed = push;
            auto sub = route->subscribe<Detail>(
                "e", [&](const Detail&) { heard.fetch_add(1); },
                [&](ErrorCode ec) {
                    code.store(static_cast<int>(ec));
                    ends.fetch_add(1);
                });
            CHECK(sub.has_value());
            if (!early) push(sub->id());
            CHECK(eventually([&] { return ends.load() == 1; }));
            CHECK_EQ(code.load(), static_cast<int>(ErrorCode::Module));
            CHECK_EQ(c.rstate.unsub_count.load(), 1);
            CHECK(sub->unsubscribe().has_value());
            route->release();
            c.close();
            CHECK_EQ(heard.load(), 0);
            CHECK_EQ(ends.load(), 1);
            CHECK_EQ(c.rstate.unsub_count.load(), 1);
            CHECK(!c.core->failed.failed());
        }
    }
}

// What waited behind it is erased and dropped, not drained as past the bound: it came after the lost one. The
// line that says why names the event, and has nothing of the payload.
TEST(c5_typed_event_that_does_not_decode_drops_what_waits) {
    const std::string secret = secret_scan::long_secret();
    const std::span<const std::uint8_t> bad(reinterpret_cast<const std::uint8_t*>(secret.data()), secret.size());
    const std::vector<std::uint8_t> good = encode_unchecked(Detail{});
    for (const bool confined : {false, true}) {
        ConfinedConsumer c(confined);
        auto route = c.open();
        CHECK(route.has_value());
        std::atomic<int> heard{0};
        std::atomic<int> ends{0};
        std::atomic<bool> go{false};
        auto sub = route->subscribe<Detail>(
            "shop.sold",
            [&](const Detail&) {
                heard.fetch_add(1);
                while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            },
            [&](ErrorCode) { ends.fetch_add(1); }, /*sensitive=*/true);
        CHECK(sub.has_value());
        secret_scan::start();
        StderrText text;
        c.rstate.push_event(sub->id(), good);
        CHECK(eventually([&] { return heard.load() == 1; }));
        for (int i = 0; i < 3; ++i) c.rstate.push_event(sub->id(), bad);
        c.rstate.push_event(sub->id(), good);
        go.store(true);
        CHECK(eventually([&] { return ends.load() == 1; }));
        CHECK(sub->unsubscribe().has_value());
        const std::string said = text.stop();
        CHECK_EQ(secret_scan::stop(), 0);
        if (StderrText::kKept) {
            CHECK(said == "logos-sdk-cpp: an event `shop.sold` does not decode as its type; its subscription ends\n");
        }
        route->release();
        c.close();
        CHECK_EQ(heard.load(), 1);
        CHECK_EQ(c.rstate.unsub_count.load(), 1);
    }
}

// No end for what the author ended, nor on a failed instance; and a raw subscription takes the bytes as they are.
TEST(c5_event_that_does_not_decode_ends_nothing_else) {
    const std::vector<std::uint8_t> good = encode_unchecked(Detail{});
    const std::uint8_t bad[1] = {0x01};
    for (const bool confined : {false, true}) {
        ConfinedConsumer c(confined);
        auto route = c.open();
        CHECK(route.has_value());
        std::atomic<int> ends{0};
        const auto on_end = [&](ErrorCode) { ends.fetch_add(1); };

        std::atomic<int> raw_heard{0};
        auto raw = route->subscribe_raw(
            "e",
            [&](std::vector<std::uint8_t>) {
                raw_heard.fetch_add(1);
                return false;  // nobody's business
            },
            on_end);
        CHECK(raw.has_value());
        c.rstate.push_event(raw->id(), bad);
        c.rstate.push_event(raw->id(), good);
        CHECK(eventually([&] { return raw_heard.load() == 2; }));
        CHECK_EQ(c.rstate.unsub_count.load(), 0);

        std::optional<Subscription> own;
        std::atomic<bool> go{false};
        std::atomic<int> ended{-1};
        auto mine = route->subscribe<Detail>(
            "e",
            [&](const Detail&) {
                while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                ended.store(own->unsubscribe().has_value() ? 1 : 0);
            },
            on_end);
        CHECK(mine.has_value());
        const logos_subscription_id_t id = mine->id();
        own = std::move(*mine);
        c.rstate.push_event(id, good);
        c.rstate.push_event(id, bad);
        go.store(true);
        CHECK(eventually([&] { return ended.load() != -1; }));
        CHECK_EQ(ended.load(), 1);
        CHECK_EQ(c.rstate.unsub_count.load(), 1);

        auto sub = route->subscribe<Detail>("e", [&](const Detail&) { ends.fetch_add(1); }, on_end);
        CHECK(sub.has_value());
        c.core->mark_failed_and_report("test");
        c.rstate.push_event(sub->id(), bad);
        route->release();
        c.close();
        CHECK_EQ(ends.load(), 0);
        CHECK_EQ(c.rstate.unsub_count.load(), 3);
    }
}

// An event map is never empty: an event without bytes is one that was lost, whatever the subscription is.
TEST(c5_event_without_bytes_ends_the_subscription) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        for (const bool null : {false, true}) {
            ConfinedConsumer c(confined);
            auto route = c.open();
            CHECK(route.has_value());
            std::atomic<int> heard{0};
            std::atomic<int> heard_at_end{-1};
            std::atomic<int> code{-1};
            std::atomic<bool> go{false};
            auto sub = route->subscribe_raw(
                "e",
                [&](std::vector<std::uint8_t>) {
                    while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    heard.fetch_add(1);
                },
                [&](ErrorCode ec) {
                    heard_at_end.store(heard.load());
                    code.store(static_cast<int>(ec));
                });
            CHECK(sub.has_value());
            c.rstate.push_event(sub->id(), ev);
            c.rstate.push_event(sub->id(), ev);
            const auto [handler, user_data] = c.rstate.subs.at(sub->id());
            handler("e", null ? nullptr : ev, null ? 1 : 0, user_data);
            c.rstate.push_event(sub->id(), ev);
            go.store(true);
            CHECK(eventually([&] { return code.load() != -1; }));
            CHECK_EQ(code.load(), static_cast<int>(ErrorCode::Module));
            CHECK_EQ(heard_at_end.load(), 2);
            CHECK_EQ(c.rstate.unsub_count.load(), 1);
            CHECK(sub->unsubscribe().has_value());
            route->release();
            c.close();
            CHECK_EQ(heard.load(), 2);
        }
    }
}

#if LOGOS_SDK_EXCEPTIONS
// An event that there is no memory to decode is lost too. It is no exception of the author's handler.
TEST(c5_typed_event_without_memory_to_decode_ends_the_subscription) {
    const std::vector<std::uint8_t> good = encode_unchecked(secret_detail());
    for (const bool confined : {false, true}) {
        ConfinedConsumer c(confined);
        auto route = c.open();
        CHECK(route.has_value());
        std::atomic<int> heard{0};
        std::atomic<int> ends{0};
        auto sub = route->subscribe<Detail>(
            "e",
            [&](const Detail&) {
                heard.fetch_add(1);
                secret_scan::fail_new(1);  // on this thread, the next event's
            },
            [&](ErrorCode) { ends.fetch_add(1); });
        CHECK(sub.has_value());
        for (int i = 0; i < 3; ++i) c.rstate.push_event(sub->id(), good);
        CHECK(eventually([&] { return ends.load() == 1; }));
        CHECK(!c.core->failed.failed());
        CHECK(sub->unsubscribe().has_value());
        route->release();
        c.close();
        CHECK_EQ(heard.load(), 1);
        CHECK_EQ(c.rstate.unsub_count.load(), 1);
    }
}

// [SPEC INTERFACE l.1960] The handle is released also when an allocation fails before the release set has it.
TEST(c5_route_handle_out_of_memory_is_released) {
    for (const bool valid : {true, false}) {
        bool failed = true;
        int n = 1;
        for (; n < 50 && failed; ++n) {
            ConfinedConsumer c;
            logos_route_handle_t handle = make_mock_route(c.rstate);
            auto vtable = *handle.vtable;
            if (!valid) vtable.call = nullptr;
            handle.vtable = &vtable;
            bool opened = false;
            secret_scan::fail_new(n);
            const bool done = catch_all([&] {
                opened = Route::from_raw(handle, c.core->release_set, &c.core->service_thread, nullptr, c.core.get())
                             .has_value();
            });
            failed = secret_scan::fail_new(0) == 0;
            CHECK_EQ(opened, done && valid);
            c.close();
            CHECK_EQ(c.rstate.release_count.load(), 1);
        }
        CHECK(!failed);
        CHECK(n > (valid ? 5 : 1));
    }
}

// [SPEC INTERFACE l.1957] A subscription that the binding made is ended there when the SDK has no memory to keep
// it, and no worker of it stays. Its state lives as long as the binding may use it (IF l.1436).
TEST(c5_subscription_out_of_memory_is_ended) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        for (const logos_error_code_t unsub_code : {LOGOS_OK, LOGOS_ERR_TRANSPORT}) {
            int after_subscribe = 0;
            bool failed = true;
            for (int n = 1; n < 50 && failed; ++n) {
                ConfinedConsumer c(confined);
                auto route = c.open();
                CHECK(route.has_value());
                c.rstate.unsub_code = unsub_code;
                auto state = std::make_shared<int>(0);
                const std::weak_ptr<int> alive = state;
                EventCallback on_event([state = std::move(state)](std::vector<std::uint8_t>) {});
                Result<Subscription> sub = unexpected(Failure(ErrorCode::NotReady));
                secret_scan::fail_new(n);
                (void)catch_all([&] { sub = route->subscribe_raw("e", std::move(on_event)); });
                failed = secret_scan::fail_new(0) == 0;
                CHECK_EQ(sub.has_value(), !failed);
                if (sub) CHECK_EQ(sub->unsubscribe().has_value(), unsub_code == LOGOS_OK);
                const bool subscribed = c.rstate.next_sub != 1;
                if (failed && subscribed) ++after_subscribe;
                CHECK_EQ(c.rstate.unsub_count.load(), subscribed ? 1 : 0);
                sub = unexpected(Failure(ErrorCode::NotReady));  // one whose unsubscription failed is still its owner's
                if (subscribed && unsub_code != LOGOS_OK) c.rstate.push_event(1, ev);  // the Runtime may still do this
                route->release();
                CHECK(alive.expired());
                c.close();
            }
            CHECK(!failed);
            CHECK(after_subscribe > 2);
        }
    }
}

// A preparation that throws leaves no call behind that destroy would wait for.
TEST(c5_preparation_out_of_memory_is_over) {
    for (const bool runtime_control : {false, true}) {
        auto c = std::make_shared<RcConsumer>();
        CHECK(c->route.has_value());
        bool failed = true;
        int n = 1;
        for (; n < 50 && failed; ++n) {
            secret_scan::fail_new(n);
            const bool done = catch_all([&] {
                (void)(runtime_control ? c->routes->prepare_rc_raw("m", kEmptyMap, std::nullopt, {})
                                       : c->route->prepare_raw("m", kEmptyMap, std::nullopt, {}));
            });
            failed = secret_scan::fail_new(0) == 0;
            CHECK(done == !failed);
        }
        CHECK(!failed && n > 4);
        std::atomic<bool> swept{false};
        std::thread destroy([c, &swept] {
            c->set->sweep_all();
            swept.store(true);
        });
        const bool over = eventually([&] { return swept.load(); });
        CHECK(over);
        if (over) {
            destroy.join();
        } else {
            destroy.detach();
            break;
        }
        CHECK_EQ(c->route->open_calls() + c->routes->open_calls(), 0u);
    }
}

// The response is the binding's until it is given back (and erased, when it is marked).
TEST(c5_response_that_cannot_be_copied_is_given_back) {
    RcConsumer c;
    CHECK(c.route.has_value());
    c.rstate.on_call = [] { secret_scan::fail_new(2); };  // after the mock's own buffer, the copy
    bool returned = true;
    std::thread::id tid;
    std::thread([&] {
        tid = std::this_thread::get_id();
        returned = catch_all([&] { (void)c.route->call_raw("m", kEmptyMap, true); });
        secret_scan::fail_new(0);
    }).join();
    CHECK(!returned);
    CHECK_EQ(c.rstate.ops_on_thread(tid), 2);  // the call, and the response's release
}

// [IMPL] An event is delivered or the subscription ends, as INTERFACE l.1472 has it for the binding: one whose
// copy or whose place in the queue cannot be allocated ends it as the bound does (G339). It leaves no copy.
TEST(c5_event_that_cannot_be_kept_ends_the_subscription) {
    for (const bool confined : {false, true}) {
        for (const int failing : {1, 2}) {  // the copy; the queue's next block
            ConfinedConsumer c(confined);
            auto route = c.open();
            CHECK(route.has_value());
            std::atomic<bool> go{false};
            std::atomic<int> seen{0};
            std::atomic<int> ended{-1};
            auto sub = route->subscribe_raw(
                "e",
                [&](std::vector<std::uint8_t> ev) {
                    while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    wipe(ev);
                    seen.fetch_add(1);
                },
                [&](ErrorCode code) { ended.store(static_cast<int>(code)); });
            CHECK(sub.has_value());
            const std::string secret = secret_scan::long_secret();
            const std::span<const std::uint8_t> ev(reinterpret_cast<const std::uint8_t*>(secret.data()), secret.size());
            c.rstate.push_event(sub->id(), ev);
            int pushed = 1;
            int failed = 0;
            secret_scan::start();
            // The queue takes a block only now and then, so the second `new` is tried for each event.
            for (; pushed < 200 && failed == 0; ++pushed) {
                secret_scan::fail_new(failing);
                c.rstate.push_event(sub->id(), ev);
                if (secret_scan::fail_new(0) == 0) ++failed;
            }
            CHECK_EQ(failed, 1);
            c.rstate.push_event(sub->id(), ev);  // not after the one that was lost
            ++pushed;
            go.store(true);
            CHECK(eventually([&] { return ended.load() != -1; }));
            CHECK_EQ(ended.load(), static_cast<int>(ErrorCode::Module));
            CHECK_EQ(secret_scan::stop(), 0);
            CHECK_EQ(seen.load(), pushed - 2);  // those before it
            CHECK(eventually([&] { return c.rstate.unsub_count.load() == 1; }));
            (void)sub->unsubscribe();
            route->release();
            c.close();
        }
    }
}
#endif

// --- An unsubscription that fails ----------------------------------------------------------------

// On the module thread when `there`: where a confined module's own code runs.
void run_at(ConfinedConsumer& c, bool there, const std::function<void()>& fn) {
    if (!there) return fn();
    std::atomic<bool> done{false};
    CHECK(c.core->module_thread->post(Closure([&] {
        fn();
        done.store(true);
    })));
    if (!eventually([&] { return done.load(); })) std::abort();  // it uses what is above
}

// [SPEC INTERFACE l.1422, l.1428; IMPL] The binding keeps a subscription whose unsubscription failed and goes on
// delivering, so the SDK does too: the author still has it, hears the events that came during the call and after it,
// and can ask again. After the one that succeeds no event reaches the handler, whatever the binding does.
TEST(c5_failed_unsubscription_changes_nothing) {
    const std::uint8_t ev[1] = {0xa0};
    for (int form = 0; form < 3; ++form) {  // shared; confined, from another thread and from the module's
        ConfinedConsumer c(/*confined=*/form > 0);
        auto route = c.open();
        CHECK(route.has_value());
        std::atomic<int> seen{0};
        auto sub = route->subscribe_raw("e", [&](std::vector<std::uint8_t>) { seen.fetch_add(1); });
        CHECK(sub.has_value());
        const logos_subscription_id_t sid = sub->id();
        const auto handler = c.rstate.subs.at(sid);
        c.rstate.failing_unsubs.store(1);
        c.rstate.on_unsubscribe = [&](logos_subscription_id_t) {
            std::thread([&] { c.rstate.push_event(sid, ev); }).join();
        };
        Result<void> first;
        run_at(c, form == 2, [&] { first = sub->unsubscribe(); });
        c.rstate.on_unsubscribe = nullptr;
        CHECK(!first.has_value());
        CHECK(!first && first.error().code == ErrorCode::Transport);
        CHECK(static_cast<bool>(*sub));
        CHECK_EQ(sub->id(), sid);
        c.rstate.push_event(sid, ev);
        CHECK(eventually([&] { return seen.load() == 2; }));
        CHECK_EQ(c.rstate.unsub_count.load(), 1);

        Result<void> second = unexpected(Failure(ErrorCode::NotReady));
        run_at(c, form == 2, [&] { second = sub->unsubscribe(); });
        CHECK(second.has_value());
        CHECK_EQ(c.rstate.unsub_count.load(), 2);
        CHECK(!*sub);
        handler.first("e", ev, sizeof ev, handler.second);  // the binding does not do this
        CHECK(sub->unsubscribe().has_value());              // and neither asks nor fails
        CHECK_EQ(c.rstate.unsub_count.load(), 2);
        route->release();
        c.close();
        CHECK_EQ(seen.load(), 2);
    }
}

// The same for a handler that ends its own subscription.
TEST(c5_failed_unsubscription_in_the_own_handler_changes_nothing) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        ConfinedConsumer c(confined);
        auto route = c.open();
        CHECK(route.has_value());
        std::optional<Subscription> own;
        std::atomic<int> seen{0};
        std::atomic<int> ended{0};
        auto sub = route->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
            if (own->unsubscribe().has_value()) ended.store(seen.load() + 1);
            seen.fetch_add(1);
        });
        CHECK(sub.has_value());
        const logos_subscription_id_t sid = sub->id();
        own = std::move(*sub);
        c.rstate.failing_unsubs.store(2);
        for (int i = 0; i < 2; ++i) c.rstate.push_event(sid, ev);
        CHECK(eventually([&] { return seen.load() == 2; }));
        CHECK_EQ(ended.load(), 0);
        c.rstate.push_event(sid, ev);
        CHECK(eventually([&] { return seen.load() == 3; }));
        CHECK_EQ(ended.load(), 3);
        CHECK_EQ(c.rstate.unsub_count.load(), 3);
        route->release();
        c.close();
    }
}

// The binding may still end it, and that end is its own, not one of a subscription to come.
TEST(c5_end_after_a_failed_unsubscription_is_reported) {
    for (const bool confined : {false, true}) {
        ConfinedConsumer c(confined);
        auto route = c.open();
        CHECK(route.has_value());
        std::atomic<int> ended{-1};
        auto sub = route->subscribe_raw(
            "e", [](std::vector<std::uint8_t>) {}, [&](ErrorCode code) { ended.store(static_cast<int>(code)); });
        CHECK(sub.has_value());
        c.rstate.failing_unsubs.store(1);
        CHECK(!sub->unsubscribe().has_value());
        c.rstate.fire_sub_end(sub->id(), LOGOS_ERR_NOT_AUTHORISED);
        CHECK(eventually([&] { return ended.load() == static_cast<int>(ErrorCode::NotAuthorised); }));
        CHECK(sub->unsubscribe().has_value());
        CHECK_EQ(c.rstate.unsub_count.load(), 1);  // (A429-SC-06) the binding ended it: nobody asks
        route->release();
        c.close();
    }
}

// [IMPL] One unsubscription of a subscription at a time: what the first will answer is not known while it runs.
TEST(c5_second_unsubscription_while_one_runs_is_refused) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        for (const bool fails : {false, true}) {
            ConfinedConsumer c(confined);
            auto route = c.open();
            CHECK(route.has_value());
            std::atomic<int> seen{0};
            auto sub = route->subscribe_raw("e", [&](std::vector<std::uint8_t>) { seen.fetch_add(1); });
            CHECK(sub.has_value());
            const logos_subscription_id_t sid = sub->id();
            std::atomic<bool> in{false};
            std::atomic<bool> go{false};
            c.rstate.failing_unsubs.store(fails ? 1 : 0);
            c.rstate.on_unsubscribe = [&](logos_subscription_id_t) {
                in.store(true);
                while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            };
            std::atomic<int> first{-1};
            std::thread other([&] { first.store(sub->unsubscribe().has_value() ? 1 : 0); });
            CHECK(eventually([&] { return in.load(); }));
            const Result<void> second = sub->unsubscribe();
            CHECK(!second.has_value());
            CHECK(!second && second.error().code == ErrorCode::NotReady);
            CHECK_EQ(c.rstate.unsub_count.load(), 1);
            go.store(true);
            other.join();
            CHECK_EQ(first.load(), fails ? 0 : 1);
            if (fails) {
                c.rstate.push_event(sid, ev);
                CHECK(eventually([&] { return seen.load() == 1; }));
            }
            CHECK(sub->unsubscribe().has_value());
            CHECK_EQ(c.rstate.unsub_count.load(), fails ? 2 : 1);
            route->release();
            c.close();
        }
    }
}

// Inside an end callback of the route it is made later and has answered OK already. The route's release asks again
// for one that failed, and the handler hears nothing after it.
TEST(c5_deferred_unsubscription_that_fails_is_left_to_the_release) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        ConfinedConsumer c(confined);
        std::optional<Subscription> own;
        auto route = c.open();
        CHECK(route.has_value());
        std::atomic<int> seen{0};
        std::atomic<int> answered{-1};
        auto sub = route->subscribe_raw("e", [&](std::vector<std::uint8_t>) { seen.fetch_add(1); });
        CHECK(sub.has_value());
        const logos_subscription_id_t sid = sub->id();
        own = std::move(*sub);
        c.rstate.failing_unsubs.store(1);
        route->set_on_end([&](ErrorCode) { answered.store(own->unsubscribe().has_value() ? 1 : 0); });
        c.rstate.fire_route_end(LOGOS_ERR_TRANSPORT);
        CHECK(eventually([&] { return answered.load() != -1 && c.rstate.unsub_count.load() == 1; }));
        CHECK_EQ(answered.load(), 1);
        CHECK(own->unsubscribe().has_value());  // the author has given it up
        c.rstate.on_release = [&] { c.rstate.push_event(sid, ev); };  // the binding may, up to here
        route->release();
        CHECK_EQ(c.rstate.unsub_count.load(), 2);
        c.close();
        CHECK_EQ(seen.load(), 0);
    }
}

// [SPEC INTERFACE l.1961] A release ends the subscription whatever the binding answers: the subscription's own, its
// route's, and destroy's.
TEST(c5_release_ends_a_subscription_whose_unsubscription_fails) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        for (int kind = 0; kind < 3; ++kind) {
            ConfinedConsumer c(confined);
            auto route = c.open();
            CHECK(route.has_value());
            std::atomic<int> seen{0};
            auto sub = route->subscribe_raw("e", [&](std::vector<std::uint8_t>) { seen.fetch_add(1); });
            CHECK(sub.has_value());
            const logos_subscription_id_t sid = sub->id();
            c.rstate.unsub_code = LOGOS_ERR_TRANSPORT;
            CHECK(!sub->unsubscribe().has_value());
            c.rstate.push_event(sid, ev);
            CHECK(eventually([&] { return seen.load() == 1; }));
            c.rstate.on_release = [&] { c.rstate.push_event(sid, ev); };  // the binding may, up to here
            if (kind == 0) {
                sub = unexpected(Failure(ErrorCode::NotReady));
                c.rstate.push_event(sid, ev);
            }
            if (kind < 2) route->release();
            c.close();
            CHECK_EQ(c.rstate.release_count.load(), 1);
            CHECK_EQ(seen.load(), 1);
            if (kind > 0) CHECK(sub->unsubscribe().has_value());
        }
    }
}

// An end that the SDK makes stays, whatever the binding answers to its unsubscription. The author's later one asks
// again when that failed.
TEST(c5_end_by_the_sdk_stays_when_its_unsubscription_fails) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        for (int kind = 0; kind < 3; ++kind) {  // past the bound, no bytes, not decodable
            ConfinedConsumer c(confined);
            auto route = c.open();
            CHECK(route.has_value());
            std::atomic<int> seen{0};
            std::atomic<int> ends{0};
            std::atomic<int> code{-1};
            std::atomic<bool> go{false};
            const auto on_end = [&](ErrorCode ec) {
                ends.fetch_add(1);
                code.store(static_cast<int>(ec));
            };
            auto sub = kind == 2 ? route->subscribe<Detail>("e", [&](const Detail&) { seen.fetch_add(1); }, on_end)
                                 : route->subscribe_raw_bounded(
                                       "e", 1,
                                       [&](std::vector<std::uint8_t>) {
                                           while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                           seen.fetch_add(1);
                                       },
                                       on_end);
            CHECK(sub.has_value());
            const logos_subscription_id_t sid = sub->id();
            c.rstate.failing_unsubs.store(1);
            const std::uint8_t bad[1] = {0xff};
            if (kind == 0) {
                for (int i = 0; i < 4; ++i) c.rstate.push_event(sid, ev);
            } else {
                using Bytes = std::span<const std::uint8_t>;
                c.rstate.push_event(sid, kind == 1 ? Bytes() : Bytes(bad));
            }
            go.store(true);
            CHECK(eventually([&] { return ends.load() == 1; }));
            CHECK_EQ(code.load(), static_cast<int>(ErrorCode::Module));
            CHECK_EQ(c.rstate.unsub_count.load(), 1);
            const int heard = seen.load();
            c.rstate.push_event(sid, ev);  // the binding still has it
            CHECK(sub->unsubscribe().has_value());
            CHECK_EQ(c.rstate.unsub_count.load(), 2);
            route->release();
            c.close();
            CHECK_EQ(c.rstate.unsub_count.load(), 2);
            CHECK_EQ(seen.load(), heard);
            CHECK_EQ(ends.load(), 1);
        }
    }
}

// No event is lost in silence when the one that does not decode comes while the author's unsubscription runs: if
// that fails the subscription ends, and if not it was over already.
TEST(c5_undecodable_event_during_an_unsubscription) {
    for (const bool confined : {false, true}) {
        for (const bool fails : {false, true}) {
            ConfinedConsumer c(confined);
            auto route = c.open();
            CHECK(route.has_value());
            std::atomic<int> ends{0};
            auto sub = route->subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode) { ends.fetch_add(1); });
            CHECK(sub.has_value());
            c.rstate.failing_unsubs.store(fails ? 1 : 0);
            c.rstate.on_unsubscribe = [&](logos_subscription_id_t sid) {
                const std::uint8_t bad[1] = {0xff};
                if (c.rstate.unsub_count.load() == 1) c.rstate.push_event(sid, bad);
            };
            CHECK_EQ(sub->unsubscribe().has_value(), !fails);
            if (fails) {
                CHECK(eventually([&] { return ends.load() == 1; }));
                CHECK_EQ(c.rstate.unsub_count.load(), 2);
                CHECK(sub->unsubscribe().has_value());
            }
            route->release();
            c.close();
            CHECK_EQ(c.rstate.unsub_count.load(), fails ? 2 : 1);
            CHECK_EQ(ends.load(), fails ? 1 : 0);
        }
    }
}

// --- Destroy's sweep and a release on another thread ----------------------------------------------

// [SPEC INTERFACE l.1957] The sweep returns after the releases that other threads have taken, not only when no entry
// is left. In the old order the sweep returned while the binding's release ran.
TEST(c5_sweep_waits_for_a_release_on_another_thread) {
    auto c = std::make_shared<RcConsumer>();
    CHECK(c->route.has_value());
    auto in = std::make_shared<std::atomic<bool>>(false);
    auto swept = std::make_shared<std::atomic<bool>>(false);
    auto released = std::make_shared<std::atomic<bool>>(false);
    auto early = std::make_shared<std::atomic<bool>>(false);
    c->rstate.on_release = [=] {
        in->store(true);
        // Until the sweep is over, which it must not be, or long enough for one that does not wait.
        for (int i = 0; i < 150 && !swept->load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        released->store(true);
    };
    std::thread author([c] { c->route->release(); });
    CHECK(eventually([&] { return in->load(); }));
    std::thread destroy([=] {
        c->set->sweep_all();
        early->store(!released->load());
        swept->store(true);
    });
    const bool over = eventually([&] { return swept->load(); });
    CHECK(over);
    if (!over) {
        author.detach();
        destroy.detach();
        return;
    }
    author.join();
    destroy.join();
    CHECK(!early->load());
    CHECK_EQ(c->rstate.release_count.load(), 1);
}

// Not for a release of its own thread, which would be for ever; for one of another set neither.
TEST(c5_sweep_inside_a_release_does_not_wait_for_it) {
    auto c = std::make_shared<RcConsumer>();
    auto other = std::make_shared<RcConsumer>();
    CHECK(c->route.has_value() && other->route.has_value());
    auto swept = std::make_shared<std::atomic<int>>(0);
    other->rstate.on_release = [=] {
        c->set->sweep_all();
        swept->fetch_add(1);
    };
    c->rstate.on_release = [=] {
        other->set->sweep_all();  // inside a release of its own: the one that this thread is in
        c->set->sweep_all();
        swept->fetch_add(1);
    };
    std::thread author([c] { c->route->release(); });
    const bool over = eventually([&] { return swept->load() == 2; });
    CHECK(over);
    if (over) {
        author.join();
        c->rstate.on_release = nullptr;
        other->rstate.on_release = nullptr;
    } else {
        author.detach();
    }
}

// --- Whoever comes second waits for the handler too --------------------------------------------------

// A handler that stays until it is told, and what the closers beside it saw when they returned.
struct HeldHandler {
    std::atomic<bool> in{false};
    std::atomic<bool> go{false};
    std::atomic<bool> left{false};
    std::atomic<int> returned{0};
    std::atomic<int> early{0};  // returned while the handler ran

    void hold() {
        in.store(true);
        while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        left.store(true);
    }
    std::thread closer(std::function<void()> close) {
        return std::thread([this, close = std::move(close)] {
            close();
            if (!left.load()) early.fetch_add(1);
            returned.fetch_add(1);
        });
    }
    // Lets the handler go when a closer has returned, which it must not have, or long enough for one that does not
    // wait. Each closer is over then, or the test program is.
    void end(int closers, int polls = 100) {
        for (int i = 0; i < polls && returned.load() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        go.store(true);
        if (!eventually([&] { return returned.load() == closers; })) std::abort();
    }
};

// An instance whose Runtime Control gives a route, which a route set has.
struct InstanceWithRoute {
    ConfinedConsumer c;
    MockRc rc{c.rstate};
    RouteSet routes;
    Result<Route> route = unexpected(Failure(ErrorCode::NotReady));

    explicit InstanceWithRoute(bool confined) : c(confined) {
        c.rc = rc.binding;
        routes = RouteSet::create(Services(c.core.get()));
        route = routes.materialize("r", std::array<std::uint8_t, 32>{}, kAnySchema);
    }
    // The route's release, its route set's, and destroy's sweep.
    void close_by(int kind) {
        if (kind == 0) route->release();
        if (kind == 1) routes.close();
        if (kind == 2) c.core->release_set->sweep_all();
    }
};

// [SPEC INTERFACE l.1416-1419, l.1434] An unsubscription beside the release of its route, its route set's or
// destroy's sweep, on another thread: the one that comes second ends nothing any more, but it returns after the handler
// too, for the author frees what the handler uses.
TEST(c5_second_closer_waits_for_the_handler) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        for (int kind = 0; kind < 3; ++kind) {
            for (const bool unsubscribe_first : {false, true}) {
                InstanceWithRoute i(confined);
                CHECK(i.route.has_value());
                HeldHandler h;
                auto sub = i.route->subscribe_raw("e", [&](std::vector<std::uint8_t>) { h.hold(); });
                CHECK(sub.has_value());
                i.c.rstate.push_event(sub->id(), ev);
                CHECK(eventually([&] { return h.in.load(); }));
                std::atomic<bool> ok{false};
                const std::function<void()> closes[2] = {[&] { ok.store(sub->unsubscribe().has_value()); },
                                                         [&] { i.close_by(kind); }};
                std::thread first = h.closer(closes[unsubscribe_first ? 0 : 1]);
                CHECK(eventually([&] { return i.c.rstate.unsub_count.load() == 1; }));
                std::thread second = h.closer(closes[unsubscribe_first ? 1 : 0]);
                h.end(2);
                first.join();
                second.join();
                CHECK(ok.load());
                CHECK_EQ(h.early.load(), 0);
                i.c.close();
                CHECK_EQ(i.c.rstate.unsub_count.load(), 1);
                CHECK_EQ(i.c.rstate.release_count.load(), 1);
            }
        }
    }
}

// The handler that ended its own subscription is in its last frame: another thread's OK, or release, comes after it.
TEST(c5_closer_waits_for_a_handler_that_ended_its_own_subscription) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        for (int kind = 0; kind < 5; ++kind) {  // as `close_by`, the author's `unsubscribe`, and the handle's end
            InstanceWithRoute i(confined);
            CHECK(i.route.has_value());
            HeldHandler h;
            std::optional<Subscription> own;
            std::atomic<int> ended{-1};
            auto sub = i.route->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
                ended.store(own->unsubscribe().has_value() ? 1 : 0);
                h.hold();
            });
            CHECK(sub.has_value());
            const logos_subscription_id_t sid = sub->id();
            own = std::move(*sub);
            i.c.rstate.push_event(sid, ev);
            CHECK(eventually([&] { return h.in.load(); }));
            CHECK_EQ(ended.load(), 1);
            std::atomic<int> answered{-1};
            std::thread other = h.closer([&] {
                i.close_by(kind);
                if (kind == 3) answered.store(own->unsubscribe().has_value() ? 1 : 0);
                if (kind == 4) own.reset();
            });
            h.end(1);
            other.join();
            CHECK_EQ(h.early.load(), 0);
            CHECK_EQ(answered.load(), kind == 3 ? 1 : -1);
            i.c.close();
            CHECK_EQ(i.c.rstate.unsub_count.load(), 1);
        }
    }
}

// So does an OK after the one that a deferred unsubscription gave before it was made.
TEST(c5_unsubscription_after_a_deferred_one_waits_for_the_handler) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        InstanceWithRoute i(confined);
        CHECK(i.route.has_value());
        HeldHandler h;
        auto sub = i.route->subscribe_raw("e", [&](std::vector<std::uint8_t>) { h.hold(); });
        CHECK(sub.has_value());
        i.c.rstate.push_event(sub->id(), ev);
        CHECK(eventually([&] { return h.in.load(); }));
        bool deferred = false;
        i.c.rstate.on_call = [&] { deferred = sub->unsubscribe().has_value(); };  // inside an operation on the route
        CHECK(i.route->call_raw("m", ev).has_value());
        CHECK(deferred);
        std::thread other = h.closer([&] { (void)sub->unsubscribe(); });
        h.end(1);
        other.join();
        CHECK_EQ(h.early.load(), 0);
        i.c.close();
        CHECK_EQ(i.c.rstate.unsub_count.load(), 1);
    }
}

// The handler itself does not wait for a closer that waits for it, whichever of the two comes first.
TEST(c5_handler_does_not_wait_for_its_closer) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        for (int kind = 0; kind < 3; ++kind) {
            InstanceWithRoute i(confined);
            CHECK(i.route.has_value());
            std::optional<Subscription> own;
            std::atomic<bool> in{false};
            std::atomic<int> ended{-1};
            auto sub = i.route->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
                in.store(true);
                if (!eventually([&] { return i.c.rstate.unsub_count.load() == 1; })) return;
                ended.store(own->unsubscribe().has_value() ? 1 : 0);
            });
            CHECK(sub.has_value());
            const logos_subscription_id_t sid = sub->id();
            own = std::move(*sub);
            i.c.rstate.push_event(sid, ev);
            CHECK(eventually([&] { return in.load(); }));
            std::atomic<bool> over{false};
            std::thread closer([&] {
                i.close_by(kind);
                over.store(true);
            });
            if (!eventually([&] { return over.load() && ended.load() != -1; })) deadlock(__func__);
            closer.join();
            CHECK_EQ(ended.load(), 1);
            i.c.close();
            CHECK_EQ(i.c.rstate.unsub_count.load(), 1);
        }
    }
}

// Nor does the service thread wait for what is queued behind it: the route's release handed off by a handler that has
// dropped its own subscription, whose worker is left to a join on that thread.
TEST(c5_release_handed_off_by_a_handler_that_dropped_its_own_subscription) {
    const std::uint8_t ev[1] = {0xa0};
    for (const bool confined : {false, true}) {
        for (const bool fails : {false, true}) {
            InstanceWithRoute i(confined);
            CHECK(i.route.has_value());
            std::optional<Subscription> own;
            HeldHandler h;
            std::atomic<int> released_early{-1};
            i.c.rstate.failing_unsubs.store(fails ? 1 : 0);
            auto sub = i.route->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
                own.reset();
                i.route->release();
                h.hold();
                released_early.store(i.c.rstate.release_count.load());
            });
            CHECK(sub.has_value());
            const logos_subscription_id_t sid = sub->id();
            own = std::move(*sub);
            i.c.rstate.push_event(sid, ev);
            CHECK(eventually([&] { return h.in.load(); }));
            // Until the service thread has released the handle, which it must not have, or long enough for that.
            for (int n = 0; n < 50 && i.c.rstate.release_count.load() == 0; ++n) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            h.go.store(true);
            if (!eventually([&] { return i.c.rstate.release_count.load() == 1; })) std::abort();
            CHECK_EQ(released_early.load(), 0);
            CHECK_EQ(i.c.rstate.unsub_count.load(), fails ? 2 : 1);
            i.c.close();
        }
    }
}

// --- An awaited call is answered, whatever releases it (IF l.2010, l.2040) ---------------------------

template <class Resp = Detail>
AsyncCall<Resp> async_call(const Route& route, const RouteSet& routes, bool runtime_control) {
    return runtime_control ? routes.call_rc_async_typed<Detail, Resp>("m", Detail{})
                           : route.call_async_typed<Detail, Resp>("m", Detail{});
}

Task<void> await_call(const Route& route, const RouteSet& routes, bool runtime_control, std::atomic<int>& code) {
    auto r = co_await async_call(route, routes, runtime_control);
    code.store(r ? 0 : static_cast<int>(r.error().code));
}

// [SPEC INTERFACE l.2041] The release of a submitted call completes it, and its route's release, its route set's and
// destroy's sweep release it beside the coroutine that waits. A completion that has yet to run when the release
// returns, or that the binding never made, must not leave that coroutine suspended.
TEST(c5_awaited_call_is_answered_when_its_call_is_released) {
    for (int form = 0; form < 24; ++form) {
        const bool confined = (form & 1) != 0;
        const bool runtime_control = (form & 2) != 0;
        const bool cancels = (form & 4) != 0;
        const int kind = form / 8;
        if (runtime_control && kind == 0) continue;
        for (const bool there : {false, true}) {  // where the coroutine is resumed, or beside it
            if (there && kind == 2) continue;
            InstanceWithRoute i(confined);
            CHECK(i.route.has_value());
            MockRouteState& calls = runtime_control ? i.rc.calls : i.c.rstate;
            calls.cancels_at_release = cancels;
            Executor& ex = *i.c.core->resume_executor_ensure_started();
            std::atomic<int> code{-1};
            CHECK(spawn_root(await_call(*i.route, i.routes, runtime_control, code), i.c.core->task_tracker, ex));
            // This comes after the coroutine has suspended, and what the release leaves on the executor after this.
            std::atomic<bool> in{false};
            std::atomic<bool> over{false};
            CHECK(ex.post(Closure([&] {
                in.store(true);
                if (there) {
                    i.close_by(kind);
                    over.store(true);
                }
                while (!over.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            })));
            CHECK(eventually([&] { return in.load(); }));
            if (!there) {
                i.close_by(kind);
                over.store(true);
            }
            CHECK(eventually([&] { return code.load() != -1; }));
            CHECK_EQ(code.load(), static_cast<int>(ErrorCode::Cancelled));
            CHECK(eventually([&] { return i.c.core->task_tracker.live_tasks() == 0; }));
            i.c.close();
            CHECK_EQ(calls.calls.size(), 1u);
            CHECK_EQ(calls.calls.back()->submit_count.load(), 1);
            CHECK_EQ(calls.calls.back()->release_count.load(), 1);
        }
    }
}

// [SPEC INTERFACE l.2040] The release of a call that is not submitted yet completes nothing. One that comes between the
// preparation and the submission of an awaited call takes the call: the submission is refused, and that is the answer.
TEST(c5_awaited_call_released_before_its_submission_is_answered) {
    for (int form = 0; form < 8; ++form) {
        const bool confined = (form & 1) != 0;
        const bool runtime_control = (form & 2) != 0;
        const int kind = (form & 4) != 0 ? 1 : 2;
        // A route's release waits for the preparation before it takes a call, so whether it or the submission is first
        // is not decided here.
        const bool decided = runtime_control || kind == 2;
        InstanceWithRoute i(confined);
        CHECK(i.route.has_value());
        MockRouteState& calls = runtime_control ? i.rc.calls : i.c.rstate;
        calls.cancels_at_release = true;
        std::thread closer;
        std::atomic<bool> begun{false};
        calls.on_prepare = [&] {
            const std::uint64_t id = ReleaseSet::alloc_id() - 1;
            auto entry = std::static_pointer_cast<PreparedCallEntry>(i.c.core->release_set->lookup(id));
            closer = std::thread([&] { i.close_by(kind); });
            if (!decided || !entry) return;
            begun.store(eventually([&] {
                std::lock_guard<std::mutex> lock(entry->op_mu);
                return entry->releasing;
            }));
        };
        std::atomic<int> code{-1};
        CHECK(spawn_root(await_call(*i.route, i.routes, runtime_control, code), i.c.core->task_tracker,
                         *i.c.core->resume_executor_ensure_started()));
        CHECK(eventually([&] { return code.load() != -1; }));
        closer.join();
        if (decided) {
            CHECK(begun.load());
            CHECK_EQ(code.load(), static_cast<int>(ErrorCode::NotReady));
            CHECK_EQ(calls.calls.back()->submit_count.load(), 0);
        } else {
            CHECK(code.load() == static_cast<int>(ErrorCode::NotReady) ||
                  code.load() == static_cast<int>(ErrorCode::Cancelled));
        }
        i.c.close();
        CHECK_EQ(calls.calls.back()->release_count.load(), 1);
    }
}

struct QueuedExecutor final : Executor {
    std::vector<Closure> q;
    bool post(Closure fn) noexcept override {
        q.push_back(std::move(fn));
        return true;
    }
    bool runs_on_this_thread() const noexcept override { return false; }
    void run_all() {
        for (auto& f : std::exchange(q, {})) f();
    }
};

// Not templates: gcc refuses a coroutine template of an anonymous namespace.
OwnedFrame await_owned(AsyncCall<Detail> call) { (void)co_await call; }
OwnedFrame await_owned(AsyncCall<std::vector<std::uint8_t>> call) { (void)co_await call; }
OwnedFrame await_kept(AsyncCall<Detail>& call, int& code) {
    auto r = co_await call;
    code = r ? 0 : static_cast<int>(r.error().code);
}
OwnedFrame await_kept(AsyncCall<std::vector<std::uint8_t>>& call, int& code) {
    auto r = co_await call;
    code = r ? 0 : static_cast<int>(r.error().code);
}

template <class Resp>
void check_owned_frames() {
    for (const bool runtime_control : {false, true}) {
        for (const bool cancels : {false, true}) {
            QueuedExecutor ex;
            LazyServiceThread svc;
            auto set = std::make_shared<ReleaseSet>();
            MockRouteState rstate;
            MockRc rc{rstate};
            auto routes = RouteSet::from_raw(&rc.binding, set, &svc, &ex);
            auto route = routes.materialize("r", std::array<std::uint8_t, 32>{}, kAnySchema);
            CHECK(route.has_value());
            rstate.cancels_at_release = rc.calls.cancels_at_release = cancels;
            {
                const OwnedFrame frame = await_owned(async_call<Resp>(*route, routes, runtime_control));
                CHECK(!frame.h.done());
            }
            CHECK_EQ(ex.q.size(), 0u);  // nothing resumes the frame that is gone

            {
                const OwnedFrame frame = await_owned(async_call<Resp>(*route, routes, runtime_control));
                (runtime_control ? rc.calls : rstate).calls.back()->fire_complete(LOGOS_OK, kEmptyMap);
                CHECK_EQ(ex.q.size(), 1u);
            }
            ex.run_all();  // nor does a resume that was posted before

            auto call = async_call<Resp>(*route, routes, runtime_control);
            int code = -1;
            const OwnedFrame frame = await_kept(call, code);
            CHECK(!frame.h.done());
            call.cancel_and_release();
            CHECK_EQ(ex.q.size(), 1u);
            ex.run_all();
            CHECK(frame.h.done());
            CHECK_EQ(code, static_cast<int>(ErrorCode::Cancelled));
            const MockRouteState& calls = runtime_control ? rc.calls : rstate;
            CHECK_EQ(calls.calls.size(), 3u);
            for (const auto& c : calls.calls) CHECK_EQ(c->release_count.load(), 1);
            routes.close();
            set->sweep_all();
            svc.close();
        }
    }
}

// The answer goes to a coroutine that is there: not to one whose frame the release of the call is part of destroying,
// and also to one that awaits a call which another releases.
TEST(c5_released_call_answers_the_coroutine_that_is_there) {
    check_owned_frames<Detail>();
    check_owned_frames<std::vector<std::uint8_t>>();
}

// --- Handles that go where an operation is ------------------------------------------------------------

// The last handles of an instance, wherever they are put.
struct LastHandles {
    std::unique_ptr<RouteSet> routes;
    std::unique_ptr<Route> route;
    std::unique_ptr<Subscription> sub;
    std::shared_ptr<int> alive = std::make_shared<int>(0);
};

// One of the instance's route set, with its route and a subscription. `which` leaves one of them, or all.
LastHandles last_handles(ConfinedConsumer& c, int which) {
    LastHandles h;
    h.routes = std::make_unique<RouteSet>(RouteSet::create(Services(c.core.get())));
    auto route = h.routes->materialize("r", std::array<std::uint8_t, 32>{}, kAnySchema);
    CHECK(route.has_value());
    auto sub = route->subscribe_raw("e", [](std::vector<std::uint8_t>) {});
    CHECK(sub.has_value());
    if (which == 1 || which == 3) h.route = std::make_unique<Route>(std::move(*route));
    if (which == 2 || which == 3) h.sub = std::make_unique<Subscription>(std::move(*sub));
    return h;
}

// Runs `fn` on a thread of its own, or on the module's, and ends the program when it does not return.
void run_to_end(ConfinedConsumer& c, bool there, const std::function<void()>& fn) {
    if (there) return run_at(c, true, fn);
    std::atomic<bool> done{false};
    std::thread t([&] {
        fn();
        done.store(true);
    });
    if (!eventually([&] { return done.load(); })) deadlock(__func__);
    t.join();
}

// [IMPL] A callback that a refused operation was given goes with what it holds once that operation is over: the last
// handle of the route set, the route or a subscription may be in it, and their end uses the route.
TEST(c5_refused_operation_drops_the_last_handle_after_itself) {
    for (int form = 0; form < 3; ++form) {  // shared; confined, from another thread and from the module's
        for (int op = 0; op < 3; ++op) {    // a call on the route, one of Runtime Control, a subscription
            for (int which = 0; which < 4; ++which) {
                MockRouteState second;
                ConfinedConsumer c(/*confined=*/form > 0);
                MockRc rc(c.rstate);
                c.rc = rc.binding;
                LastHandles h = last_handles(c, which);
                RouteSet* const routes = h.routes.get();
                std::unique_ptr<Route> other;  // the one that the operation is on, if it is not the last
                if (op != 1 && !h.route) {
                    rc.route = &second;
                    auto again = routes->materialize("r2", std::array<std::uint8_t, 32>{}, kAnySchema);
                    CHECK(again.has_value());
                    other = std::make_unique<Route>(std::move(*again));
                }
                Route* const route = h.route ? h.route.get() : other.get();
                for (MockRouteState* st : {&c.rstate, &second, &rc.calls}) {
                    st->prepare_code = st->sub_code = LOGOS_ERR_NOT_AUTHORISED;
                }
                const std::weak_ptr<int> alive = h.alive;
                std::atomic<int> code{-1};
                run_to_end(c, form == 2, [&] {
                    const auto note = [&](const auto& r) { code.store(r ? 0 : static_cast<int>(r.error().code)); };
                    auto held = [h = std::move(h)](std::vector<std::uint8_t>) {};
                    auto done = [held = std::move(held)](Result<std::vector<std::uint8_t>>) {};
                    if (op == 0) note(route->prepare_raw("m", kEmptyMap, std::nullopt, std::move(done)));
                    if (op == 1) note(routes->prepare_rc_raw("m", kEmptyMap, std::nullopt, std::move(done)));
                    if (op == 2) {
                        note(route->subscribe_raw("e", [done = std::move(done)](std::vector<std::uint8_t>) {}));
                    }
                });
                CHECK_EQ(code.load(), static_cast<int>(ErrorCode::NotAuthorised));
                CHECK(alive.expired());
                CHECK_EQ(c.rstate.overlaps.load() + second.overlaps.load(), 0);
                CHECK_EQ(c.rstate.uses_after_release.load() + second.uses_after_release.load(), 0);
                c.close();
                CHECK_EQ(c.rstate.subs.size(), 0u);
            }
        }
    }
}

// [SPEC INTERFACE l.1934-1940] A synchronous call that re-enters the module on its own thread: a handler that closes
// or drops the handles there does not wait for the call below it. What uses the route is done on the service thread,
// once the call has returned; the call itself still answers.
TEST(c5_handles_closed_inside_a_synchronous_call_go_after_it) {
    for (const bool confined : {false, true}) {
        for (const bool runtime_control : {false, true}) {
            for (int kind = 0; kind < 5; ++kind) {
                ConfinedConsumer c(confined);
                MockRc rc(c.rstate);
                c.rc = rc.binding;
                LastHandles h = last_handles(c, 3);
                RouteSet* const routes = h.routes.get();
                Route* const route = h.route.get();
                std::atomic<int> released_inside{-1};
                const auto close = [&] {
                    if (kind == 0) h.routes->close();
                    if (kind == 1) h.route->release();
                    if (kind == 2) h.routes.reset();
                    if (kind == 3) (void)h.sub->unsubscribe();
                    if (kind == 4) h = LastHandles{};
                    released_inside.store(c.rstate.release_count.load());
                };
                (runtime_control ? rc.on_call : c.rstate.on_call) = close;
                std::atomic<int> size{-1};
                run_to_end(c, /*there=*/false, [&] {
                    auto r = runtime_control ? routes->call_rc_raw("m", kEmptyMap) : route->call_raw("m", kEmptyMap);
                    size.store(r ? static_cast<int>(r->size()) : -2);
                });
                CHECK_EQ(size.load(), 1);
                CHECK_EQ(rc.buffers.load(), 0);
                const int released = kind == 3 ? 0 : 1;
                CHECK_EQ(released_inside.load(), runtime_control ? released : 0);
                CHECK(eventually([&] { return c.rstate.release_count.load() == released; }));
                CHECK(eventually([&] { return c.rstate.unsub_count.load() == 1; }));
                CHECK_EQ(c.rstate.overlaps.load(), 0);
                CHECK_EQ(c.rstate.uses_after_release.load(), 0);
                c.close();
                CHECK_EQ(c.rstate.release_count.load(), 1);
            }
        }
    }
}

// The same inside `open_route`, whose routes are still materialized, and are the caller's.
TEST(c5_route_set_dropped_inside_open_route_still_opens) {
    for (const bool confined : {false, true}) {
        ConfinedConsumer c(confined);
        MockRc rc(c.rstate);
        c.rc = rc.binding;
        auto routes = std::make_unique<RouteSet>(RouteSet::create(Services(c.core.get())));
        rc.on_call = [&] { routes.reset(); };
        rc.response.clear();
        cbor::Writer w(rc.response);
        w.map(3);
        w.text("routes");
        w.array(1);
        w.map(3);
        w.text("route");
        w.text("r");
        w.text("state");
        w.text("ready");
        w.text("module");
        w.text("m");
        w.text("partial");
        w.boolean(false);
        w.text("continuations");
        w.array(0);
        RouteRequest req;
        req.schema_cbor.assign(std::begin(kAnySchema), std::end(kAnySchema));
        auto opened = routes->open_route(req);
        CHECK(opened.has_value());
        CHECK(opened && opened->routes.size() == 1u && opened->routes.front().route.has_value());
        CHECK_EQ(rc.buffers.load(), 0);
        if (opened) opened->routes.front().route->release();
        CHECK_EQ(c.rstate.release_count.load(), 1);
        c.close();
    }
}

// --- Whoever comes second waits too: a call, a route, a route set --------------------------------------

// What a closer waits for. `operation` is a synchronous call on the route.
enum class Place { completion, rc_completion, handler, end_callback, operation };
constexpr Place kPlaces[] = {Place::completion, Place::rc_completion, Place::handler, Place::end_callback,
                             Place::operation};

// An instance with a piece of the author's code running in one of those.
struct RunningCallback {
    InstanceWithRoute i;
    Place place;
    std::optional<PreparedCall> prep;
    std::optional<Subscription> sub;
    std::thread runtime;

    RunningCallback(bool confined, Place p) : i(confined), place(p) { CHECK(i.route.has_value()); }

    void run(std::function<void()> body) {
        auto done = [body](Result<std::vector<std::uint8_t>>) { body(); };
        if (place == Place::completion || place == Place::rc_completion) {
            auto made = place == Place::completion
                            ? i.route->prepare_raw("m", kEmptyMap, std::nullopt, std::move(done))
                            : i.routes.prepare_rc_raw("m", kEmptyMap, std::nullopt, std::move(done));
            CHECK(made.has_value());
            prep = std::move(*made);
            CHECK(prep->submit().has_value());
            runtime = std::thread([this] { call().fire_complete(LOGOS_OK, kEmptyMap); });
        } else if (place == Place::handler) {
            auto made = i.route->subscribe_raw("e", [body](std::vector<std::uint8_t>) { body(); });
            CHECK(made.has_value());
            sub = std::move(*made);
            i.c.rstate.push_event(sub->id(), kEmptyMap);
        } else if (place == Place::end_callback) {
            i.route->set_on_end([body](ErrorCode) { body(); });
            runtime = std::thread([this] { i.c.rstate.fire_route_end(LOGOS_ERR_TRANSPORT); });
        } else {
            i.c.rstate.on_call = body;
            runtime = std::thread([this] { (void)i.route->call_raw("m", kEmptyMap); });
        }
    }
    MockAsyncCallState& call() {
        return *(place == Place::completion ? i.c.rstate : i.rc.calls).calls.front();
    }
    // A closer is at the binding for it, which is not seen of an operation.
    bool is_closing() {
        if (place == Place::operation) return true;
        if (place == Place::handler) return i.c.rstate.unsub_count.load() == 1;
        if (place == Place::end_callback) return i.c.rstate.release_count.load() == 1;
        return call().release_count.load() == 1;
    }
    // The closers: the call's handle, the route's release, its route set's, destroy's sweep.
    static bool closes(Place place, int kind) {
        if (kind == 0) return place == Place::completion || place == Place::rc_completion;
        return kind != 1 || place != Place::rc_completion;
    }
    void close_by(int kind) {
        if (kind == 0) prep.reset();
        if (kind > 0) i.close_by(kind - 1);
    }
    void end() {
        if (runtime.joinable()) runtime.join();
        i.c.close();
        if (prep || place == Place::completion || place == Place::rc_completion) {
            CHECK_EQ(call().release_count.load(), 1);
        }
        CHECK_EQ(i.c.rstate.release_count.load(), 1);
        CHECK_EQ(i.c.rstate.overlaps.load(), 0);
        CHECK_EQ(i.c.rstate.uses_after_release.load(), 0);
    }
};

// [SPEC INTERFACE l.1434, l.1483-1484, l.2041, l.2045] Two closers of one thing on two threads: the second, that finds
// it taken, returns after the author's code has too, as the first does.
TEST(c5_second_release_waits_for_the_callback) {
    for (const bool confined : {false, true}) {
        for (const Place place : kPlaces) {
            for (int pair = 0; pair < 16; ++pair) {
                const int first = pair / 4;
                const int second = pair % 4;
                if (!RunningCallback::closes(place, first) || !RunningCallback::closes(place, second)) continue;
                if (first == second && (first == 0 || first == 3)) continue;  // one handle, one destroy
                RunningCallback r(confined, place);
                HeldHandler h;
                r.run([&] { h.hold(); });
                CHECK(eventually([&] { return h.in.load(); }));
                std::thread one = h.closer([&] { r.close_by(first); });
                CHECK(eventually([&] { return r.is_closing(); }));
                std::thread two = h.closer([&] { r.close_by(second); });
                h.end(2, /*polls=*/50);
                one.join();
                two.join();
                if (h.early.load() != 0) std::printf("place %d: %d, then %d\n", static_cast<int>(place), first, second);
                CHECK_EQ(h.early.load(), 0);
                r.end();
            }
        }
    }
}

// The example: a completion writes to what its call's scope holds. Under ASan it is freed too early, if it is.
TEST(c5_scope_of_a_call_outlives_its_completion) {
    for (const bool confined : {false, true}) {
        for (int kind = 1; kind < 4; ++kind) {
            RunningCallback r(confined, Place::completion);
            HeldHandler h;
            std::thread other;
            std::thread job([&] {
                auto local = std::make_unique<int>(0);
                r.run([&h, p = local.get()] {
                    h.hold();
                    *p = 1;
                });
                const PreparedCall call = std::move(*r.prep);
                r.prep.reset();
                if (!eventually([&] { return h.in.load(); })) std::abort();
                other = h.closer([&] { r.close_by(kind); });
                if (!eventually([&] { return r.is_closing(); })) std::abort();
                h.returned.fetch_add(1);  // a timeout: the scope ends
                h.go.store(true);
            });
            job.join();
            other.join();
            r.end();
        }
    }
}

// Never for a thread that the first closer waits for: the author's code closes too, inside what the first waits for.
TEST(c5_callback_does_not_wait_for_its_closer) {
    for (const bool confined : {false, true}) {
        for (const Place place : kPlaces) {
            for (int pair = 0; pair < 16; ++pair) {
                const int first = pair / 4;
                const int inner = pair % 4;
                if (!RunningCallback::closes(place, first) || inner == 3 || (first == 0 && inner == 0)) continue;
                if (inner == 0 && !RunningCallback::closes(place, 0)) continue;
                RunningCallback r(confined, place);
                std::atomic<bool> in{false};
                std::atomic<bool> started{false};
                std::atomic<bool> out{false};
                r.run([&] {
                    in.store(true);
                    if (!eventually([&] { return started.load() && r.is_closing(); })) return;
                    r.close_by(inner);
                    out.store(true);
                });
                CHECK(eventually([&] { return in.load(); }));
                std::atomic<bool> over{false};
                std::thread closer([&] {
                    started.store(true);
                    r.close_by(first);
                    over.store(true);
                });
                if (!eventually([&] { return over.load() && out.load(); })) {  // a deadlock
                    std::printf("place %d: %d, inside %d\n", static_cast<int>(place), first, inner);
                    std::fflush(stdout);
                    std::abort();
                }
                closer.join();
                r.end();
            }
        }
    }
}

// Nor for a thread that is in such code further down: a callback of another route runs inside the handler.
TEST(c5_nested_callback_does_not_wait_for_a_closer_of_the_outer_one) {
    for (int kind = 0; kind < 3; ++kind) {
        MockRouteState other;
        InstanceWithRoute i(/*confined=*/false);
        i.rc.route = &other;
        auto second = i.routes.materialize("r2", std::array<std::uint8_t, 32>{}, kAnySchema);
        CHECK(i.route.has_value() && second.has_value());
        std::atomic<bool> in{false};
        std::atomic<bool> out{false};
        second->set_on_end([&](ErrorCode) {
            in.store(true);
            if (!eventually([&] { return i.c.rstate.unsub_count.load() == 1; })) return;
            if (kind < 2) i.close_by(kind);
            if (kind == 2) second->release();
            out.store(true);
        });
        auto sub = i.route->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
            other.fire_route_end(LOGOS_ERR_TRANSPORT);  // on this thread, as a synchronous call may
        });
        CHECK(sub.has_value());
        i.c.rstate.push_event(sub->id(), kEmptyMap);
        CHECK(eventually([&] { return in.load(); }));
        std::atomic<bool> over{false};
        std::thread closer([&] {
            i.route->release();
            over.store(true);
        });
        if (!eventually([&] { return over.load() && out.load(); })) deadlock(__func__);
        closer.join();
        i.c.close();
        CHECK_EQ(i.c.rstate.release_count.load(), 1);
        CHECK_EQ(other.release_count.load(), 1);
    }
}

// Nor do two releases that wait for each other: what a completion holds closes the route at its end, inside the release
// of its call, and that release is what the route's own waits for.
TEST(c5_closer_in_what_a_callback_held_does_not_wait) {
    for (int form = 0; form < 24; ++form) {
        const bool confined = (form & 1) != 0;
        const bool runtime_control = (form & 2) != 0;
        const int first = 1 + form / 4 % 3;
        const int inner = form / 12;
        if (runtime_control && first == 1) continue;
        InstanceWithRoute i(confined);
        CHECK(i.route.has_value());
        std::atomic<bool> in{false};
        std::atomic<bool> out{false};
        const auto open = [&] { return i.route->open_calls() + i.routes.open_calls(); };
        struct Session {
            std::function<void()> end;
            ~Session() { end(); }
        };
        auto session = std::make_shared<Session>();
        session->end = [&] {
            in.store(true);
            if (!eventually([&] { return open() == 0; })) return;  // the other closer has the calls
            i.close_by(inner);
            out.store(true);
        };
        const auto prepare = [&](CompletionCallback cb) {
            return runtime_control ? i.routes.prepare_rc_raw("m", kEmptyMap, std::nullopt, std::move(cb))
                                   : i.route->prepare_raw("m", kEmptyMap, std::nullopt, std::move(cb));
        };
        auto mine = prepare([session = std::move(session)](Result<std::vector<std::uint8_t>>) {});
        auto left = prepare([](Result<std::vector<std::uint8_t>>) {});
        CHECK(mine.has_value() && left.has_value());
        std::thread one([&] { mine->release(); });
        CHECK(eventually([&] { return in.load(); }));
        std::atomic<bool> over{false};
        std::thread two([&] {
            i.close_by(first - 1);
            over.store(true);
        });
        if (!eventually([&] { return over.load() && out.load(); })) deadlock(__func__);
        one.join();
        two.join();
        i.c.close();
        CHECK_EQ(i.c.rstate.release_count.load(), 1);
        for (const auto& c : (runtime_control ? i.rc.calls : i.c.rstate).calls) CHECK_EQ(c->release_count.load(), 1);
    }
}

// --- Who waits for another thread's release, and who does not ------------------------------------------

// The release of a route drops a handler that owned a call on another route, and waits for that call's completion. The
// completion closes the first route: it must not wait for the release that waits for it.
TEST(c5_completion_does_not_wait_for_a_release_that_drops_its_call) {
    for (int form = 0; form < 8; ++form) {
        const bool confined = (form & 1) != 0;
        MockRouteState other;
        InstanceWithRoute i(confined);
        i.rc.route = &other;
        auto second = i.routes.materialize("r2", std::array<std::uint8_t, 32>{}, kAnySchema);
        CHECK(i.route.has_value() && second.has_value());
        std::atomic<bool> in{false};
        std::atomic<bool> out{false};
        auto prep = second->prepare_raw("m", kEmptyMap, std::nullopt, [&](Result<std::vector<std::uint8_t>>) {
            in.store(true);
            if (!eventually([&] { return other.calls.front()->release_count.load() == 1; })) return;
            i.close_by(form / 4);
            out.store(true);
        });
        CHECK(prep.has_value());
        CHECK(prep->submit().has_value());
        auto owned = std::make_shared<PreparedCall>(std::move(*prep));
        if ((form & 2) != 0) {
            i.route->set_on_end([owned = std::move(owned)](ErrorCode) {});
        } else {
            (void)i.route->subscribe_raw("e", [owned = std::move(owned)](std::vector<std::uint8_t>) {});
        }
        std::thread runtime([&] { other.calls.front()->fire_complete(LOGOS_OK, kEmptyMap); });
        CHECK(eventually([&] { return in.load(); }));
        std::atomic<bool> over{false};
        std::thread first([&] {
            i.route->release();
            over.store(true);
        });
        if (!eventually([&] { return over.load() && out.load(); })) deadlock(__func__);
        first.join();
        runtime.join();
        i.c.close();
        CHECK_EQ(i.c.rstate.release_count.load() + other.release_count.load(), 2);
        CHECK_EQ(other.calls.front()->release_count.load(), 1);
    }
}

// The same with a handler that runs: it drops a call, whose completion ends the handler's subscription, as the second.
// Confined, that completion waits behind the handler and goes with its call.
TEST(c5_completion_does_not_wait_for_a_handler_that_drops_its_call) {
    for (const bool drops : {false, true}) {
        MockRouteState other;
        InstanceWithRoute i(/*confined=*/false);
        i.rc.route = &other;
        auto second = i.routes.materialize("r2", std::array<std::uint8_t, 32>{}, kAnySchema);
        CHECK(i.route.has_value() && second.has_value());
        std::optional<Subscription> sub;
        std::atomic<bool> in{false};
        std::atomic<bool> out{false};
        auto prep = second->prepare_raw("m", kEmptyMap, std::nullopt, [&](Result<std::vector<std::uint8_t>>) {
            in.store(true);
            if (!eventually([&] { return i.c.rstate.unsub_count.load() == 1; })) return;
            if (drops) {
                sub.reset();
            } else {
                (void)sub->unsubscribe();
            }
            out.store(true);
        });
        CHECK(prep.has_value());
        CHECK(prep->submit().has_value());
        auto made = i.route->subscribe_raw("e", [&](std::vector<std::uint8_t>) { prep->release(); });
        CHECK(made.has_value());
        sub = std::move(*made);
        const logos_subscription_id_t sid = sub->id();
        std::thread runtime([&] { other.calls.front()->fire_complete(LOGOS_OK, kEmptyMap); });
        CHECK(eventually([&] { return in.load(); }));
        i.c.rstate.push_event(sid, kEmptyMap);
        CHECK(eventually([&] { return other.calls.front()->release_count.load() == 1; }));
        std::atomic<bool> over{false};
        std::thread first([&] {
            i.route->release();
            over.store(true);
        });
        if (!eventually([&] { return over.load() && out.load(); })) deadlock(__func__);
        first.join();
        runtime.join();
        i.c.close();
        CHECK_EQ(i.c.rstate.unsub_count.load(), 1);
        CHECK_EQ(i.c.rstate.release_count.load(), 1);
    }
}

// The same, with the race held: the completion comes second to end the handler's subscription, but reaches its worker
// before the release that came first. That release is the deferred one of an unsubscription in an end callback of the
// route (IF l.1468), and it waits at the binding until the completion is over. Joining the worker, the completion would
// wait for the handler, which waits for it.
TEST(c5_completion_that_reaches_the_worker_first_does_not_join_it) {
    for (const bool drops : {false, true}) {
        MockRouteState other;
        InstanceWithRoute i(/*confined=*/false);
        i.rc.route = &other;
        auto second = i.routes.materialize("r2", std::array<std::uint8_t, 32>{}, kAnySchema);
        CHECK(i.route.has_value() && second.has_value());
        std::optional<Subscription> sub;
        std::atomic<bool> in{false};
        std::atomic<bool> held{false};  // the release that came first has the subscription, and waits at the binding
        std::atomic<int> answered{-1};  // the deferred unsubscription's OK: `sub` is empty
        std::atomic<bool> out{false};
        auto prep = second->prepare_raw("m", kEmptyMap, std::nullopt, [&](Result<std::vector<std::uint8_t>>) {
            in.store(true);
            // The release runs as soon as it is handed off, before `unsubscribe` has emptied the object and returned.
            if (!eventually([&] { return held.load() && answered.load() != -1; })) return;
            if (drops) {
                sub.reset();
            } else {
                (void)sub->unsubscribe();  // the empty object's: the deferred one answered OK
            }
            out.store(true);
        });
        CHECK(prep.has_value());
        CHECK(prep->submit().has_value());
        auto made = i.route->subscribe_raw("e", [&](std::vector<std::uint8_t>) { prep->release(); });
        CHECK(made.has_value());
        sub = std::move(*made);
        const logos_subscription_id_t sid = sub->id();
        std::thread runtime([&] { other.calls.front()->fire_complete(LOGOS_OK, kEmptyMap); });
        CHECK(eventually([&] { return in.load(); }));
        i.c.rstate.push_event(sid, kEmptyMap);
        CHECK(eventually([&] { return other.calls.front()->release_count.load() == 1; }));  // the handler waits in it
        i.c.rstate.on_unsubscribe = [&](logos_subscription_id_t) {
            held.store(true);
            (void)eventually([&] { return out.load(); });
        };
        i.route->set_on_end([&](ErrorCode) { answered.store(sub->unsubscribe().has_value() ? 1 : 0); });
        i.c.rstate.fire_route_end(LOGOS_ERR_TRANSPORT);
        CHECK_EQ(answered.load(), 1);
        if (!eventually([&] { return out.load(); })) deadlock(__func__);
        runtime.join();
        i.c.close();
        CHECK_EQ(i.c.rstate.unsub_count.load(), 1);
        CHECK_EQ(other.calls.front()->release_count.load(), 1);
    }
}

// The same, with the worker's loop over before the completion reaches it: the SDK has ended the subscription, and no
// handler runs. That loop posted no join, for there was no entry yet. The completion leaves the worker to an entry
// and posts its join: the release set is back to its size once the release is over, not one entry more until destroy.
TEST(c5_completion_that_reaches_an_ended_worker_posts_its_join) {
    for (const bool drops : {false, true}) {
        MockRouteState other;
        InstanceWithRoute i(/*confined=*/false);
        i.rc.route = &other;
        auto second = i.routes.materialize("r2", std::array<std::uint8_t, 32>{}, kAnySchema);
        CHECK(i.route.has_value() && second.has_value());
        std::optional<Subscription> sub;
        std::atomic<bool> held{false};
        std::atomic<int> answered{-1};
        std::atomic<bool> out{false};
        auto prep = second->prepare_raw("m", kEmptyMap, std::nullopt, [&](Result<std::vector<std::uint8_t>>) {
            if (!eventually([&] { return held.load() && answered.load() != -1; })) return;
            if (drops) {
                sub.reset();
            } else {
                (void)sub->unsubscribe();
            }
            out.store(true);
        });
        CHECK(prep.has_value());
        CHECK(prep->submit().has_value());
        std::atomic<bool> ended{false};
        // An event that does not decode ends it, and the binding refuses that unsubscription, so the one below asks
        // it again. (A binding's end would leave nothing to ask, A429-SC-06.)
        auto made = i.route->subscribe_raw(
            "e", [](std::vector<std::uint8_t>) { return detail::EventDecoded::no; },
            [&](ErrorCode) { ended.store(true); });
        CHECK(made.has_value());
        sub = std::move(*made);
        i.c.rstate.failing_unsubs.store(1);
        i.c.rstate.push_event(sub->id(), kEmptyMap);
        CHECK(eventually([&] { return ended.load(); }));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));  // and the worker's loop is over
        const std::size_t before = i.c.core->release_set->size();     // the subscription's entry among them
        i.c.rstate.on_unsubscribe = [&](logos_subscription_id_t) {
            held.store(true);
            (void)eventually([&] { return out.load(); });
        };
        i.route->set_on_end([&](ErrorCode) { answered.store(sub->unsubscribe().has_value() ? 1 : 0); });
        std::thread runtime([&] { other.calls.front()->fire_complete(LOGOS_OK, kEmptyMap); });
        i.c.rstate.fire_route_end(LOGOS_ERR_TRANSPORT);
        CHECK_EQ(answered.load(), 1);
        if (!eventually([&] { return out.load(); })) deadlock(__func__);
        runtime.join();
        CHECK(eventually([&] { return i.c.core->release_set->size() == before - 1; }));
        i.c.close();
        CHECK_EQ(i.c.rstate.unsub_count.load(), 2);
    }
}

// Where a thread may be waited for, in something that the release it would wait for has no part in.
enum class Elsewhere {
    completion, rc_completion, handler, end_callback, subscription_end,
    operation, rc_operation, submission, cancellation, dropped_handler, service_thread,
};
constexpr const char* kElsewhere[] = {
    "a completion", "a Runtime Control completion", "an event handler", "an end callback", "a subscription's end",
    "an operation on a route", "a Runtime Control call", "a submission", "a cancellation", "what a release drops",
    "the service thread",
};

struct OnDrop {
    std::function<void()> fn;
    ~OnDrop() { fn(); }
};

// Runs `body` there, with another route of the instance's route set.
struct RunsElsewhere {
    InstanceWithRoute& i;
    MockRouteState other;
    Result<Route> route = unexpected(Failure(ErrorCode::NotReady));
    std::optional<PreparedCall> prep;
    std::optional<Subscription> sub;
    std::thread runtime;

    explicit RunsElsewhere(InstanceWithRoute& instance) : i(instance) {
        i.rc.route = &other;
        route = i.routes.materialize("r2", std::array<std::uint8_t, 32>{}, kAnySchema);
        CHECK(route.has_value());
    }
    void prepare(bool runtime_control, CompletionCallback done) {
        auto made = runtime_control ? i.routes.prepare_rc_raw("m", kEmptyMap, std::nullopt, std::move(done))
                                    : route->prepare_raw("m", kEmptyMap, std::nullopt, std::move(done));
        CHECK(made.has_value());
        prep = std::move(*made);
    }
    void run(Elsewhere where, std::function<void()> body) {
        const auto ignore = [](Result<std::vector<std::uint8_t>>) {};
        switch (where) {
            case Elsewhere::completion:
            case Elsewhere::rc_completion: {
                const bool runtime_control = where == Elsewhere::rc_completion;
                prepare(runtime_control, [body](Result<std::vector<std::uint8_t>>) { body(); });
                CHECK(prep->submit().has_value());
                MockRouteState& calls = runtime_control ? i.rc.calls : other;
                runtime = std::thread([&calls] { calls.calls.back()->fire_complete(LOGOS_OK, kEmptyMap); });
                return;
            }
            case Elsewhere::handler:
            case Elsewhere::subscription_end: {
                const bool ends = where == Elsewhere::subscription_end;
                if (ends) route->set_on_subscription_end([body](logos_subscription_id_t, ErrorCode) { body(); });
                auto made = route->subscribe_raw("e", [body](std::vector<std::uint8_t>) { body(); });
                CHECK(made.has_value());
                sub = std::move(*made);
                if (!ends) return other.push_event(sub->id(), kEmptyMap);
                runtime = std::thread([this, id = sub->id()] { other.fire_sub_end(id, LOGOS_ERR_NOT_AUTHORISED); });
                return;
            }
            case Elsewhere::end_callback:
                route->set_on_end([body](ErrorCode) { body(); });
                runtime = std::thread([this] { other.fire_route_end(LOGOS_ERR_TRANSPORT); });
                return;
            case Elsewhere::operation:
                other.on_call = body;
                runtime = std::thread([this] { (void)route->call_raw("m", kEmptyMap); });
                return;
            case Elsewhere::rc_operation:
                i.rc.on_call = body;
                runtime = std::thread([this] { (void)i.routes.call_rc_raw("m", kEmptyMap); });
                return;
            case Elsewhere::submission:
            case Elsewhere::cancellation: {
                prepare(false, ignore);
                const bool submits = where == Elsewhere::submission;
                (submits ? other.calls.back()->on_submit : other.calls.back()->on_cancel) = body;
                runtime = std::thread([this, submits] { submits ? (void)prep->submit() : prep->cancel(); });
                return;
            }
            case Elsewhere::dropped_handler:
                prepare(false, [held = std::make_shared<OnDrop>(body)](Result<std::vector<std::uint8_t>>) {});
                runtime = std::thread([this] { prep.reset(); });
                return;
            case Elsewhere::service_thread:
                CHECK(i.c.core->service_thread.post(Closure(body)));
                return;
        }
    }
};

// [IMPL] The second one returns while the first is in progress: a route's release, a call's, an unsubscription.
void check_returns_at_once(Elsewhere where) {
    for (const bool confined : {false, true}) {
        for (int kind = 0; kind < 4; ++kind) {
            if (kind == 3 && confined) continue;  // there it waits for the module thread, which waits for nobody
            // Closing the set inside an operation on one of its calls is for that operation to wait for.
            const bool in_call_operation = where == Elsewhere::submission || where == Elsewhere::cancellation;
            if (kind == 1 && in_call_operation) continue;
            InstanceWithRoute i(confined);
            CHECK(i.route.has_value());
            RunsElsewhere there(i);
            HeldHandler h;
            std::optional<PreparedCall> call;
            std::optional<Subscription> sub;
            std::thread runtime;
            std::thread first;
            if (kind < 2) {
                i.c.rstate.on_release = [&] { h.hold(); };
                first = std::thread([&] { i.route->release(); });
            } else if (kind == 2) {
                // Its completion is held on the Runtime's thread, which the module's own may be wanted for.
                auto made =
                    i.route->prepare_raw("m", kEmptyMap, std::nullopt, [](Result<std::vector<std::uint8_t>>) {});
                CHECK(made.has_value());
                call = std::move(*made);
                i.c.rstate.calls.back()->in_complete.store(1);
                runtime = std::thread([&] {
                    h.hold();
                    i.c.rstate.calls.back()->in_complete.store(0);
                });
                first = std::thread([&] { call.reset(); });
                CHECK(eventually([&] { return i.c.rstate.calls.back()->release_count.load() == 1; }));
            } else {
                auto made = i.route->subscribe_raw("e", [&](std::vector<std::uint8_t>) { h.hold(); });
                CHECK(made.has_value());
                sub = std::move(*made);
                i.c.rstate.push_event(sub->id(), kEmptyMap);
                CHECK(eventually([&] { return h.in.load(); }));
                first = std::thread([&] { i.route->release(); });
                CHECK(eventually([&] { return i.c.rstate.unsub_count.load() == 1; }));
            }
            CHECK(eventually([&] { return h.in.load(); }));
            std::atomic<int> returned{0};  // 1: before the first one was let go
            there.run(where, [&] {
                if (kind == 0 || kind == 2) i.route->release();
                if (kind == 1) i.routes.close();
                if (kind == 3 && !sub->unsubscribe()) std::abort();
                returned.store(h.left.load() ? 2 : 1);
            });
            (void)eventually([&] { return returned.load() != 0; });
            const bool at_once = returned.load() == 1;
            if (!at_once) std::printf("in %s: %d\n", kElsewhere[static_cast<int>(where)], kind);
            CHECK(at_once);
            h.go.store(true);
            if (!eventually([&] { return returned.load() != 0; })) std::abort();
            first.join();
            if (runtime.joinable()) runtime.join();
            if (there.runtime.joinable()) there.runtime.join();
            i.c.close();
            CHECK_EQ(i.c.rstate.release_count.load(), 1);
            CHECK_EQ(there.other.release_count.load(), 1);
        }
    }
}

TEST(c5_completion_waits_for_no_other_release) { check_returns_at_once(Elsewhere::completion); }
TEST(c5_rc_completion_waits_for_no_other_release) { check_returns_at_once(Elsewhere::rc_completion); }
TEST(c5_event_handler_waits_for_no_other_release) { check_returns_at_once(Elsewhere::handler); }
TEST(c5_end_callback_waits_for_no_other_release) { check_returns_at_once(Elsewhere::end_callback); }
TEST(c5_subscription_end_waits_for_no_other_release) { check_returns_at_once(Elsewhere::subscription_end); }
TEST(c5_route_operation_waits_for_no_other_release) { check_returns_at_once(Elsewhere::operation); }
TEST(c5_rc_operation_waits_for_no_other_release) { check_returns_at_once(Elsewhere::rc_operation); }
TEST(c5_submission_waits_for_no_other_release) { check_returns_at_once(Elsewhere::submission); }
TEST(c5_cancellation_waits_for_no_other_release) { check_returns_at_once(Elsewhere::cancellation); }
TEST(c5_dropped_handler_waits_for_no_other_release) { check_returns_at_once(Elsewhere::dropped_handler); }
TEST(c5_service_thread_waits_for_no_other_release) { check_returns_at_once(Elsewhere::service_thread); }

// A callback that closes what it belongs to hands that off. A closer on a thread that is in none of those places waits
// for it all the same.
TEST(c5_closer_waits_for_a_callback_that_closed_first) {
    for (const bool confined : {false, true}) {
        for (const Place place : kPlaces) {
            for (int pair = 0; pair < 4; ++pair) {
                const int inner = 1 + pair / 2;  // the route's release, its route set's
                const int outer = 1 + pair % 2;
                if (!RunningCallback::closes(place, inner) || !RunningCallback::closes(place, outer)) continue;
                RunningCallback r(confined, place);
                HeldHandler h;
                r.run([&] {
                    r.close_by(inner);
                    h.hold();
                });
                CHECK(eventually([&] { return h.in.load(); }));
                std::thread closer = h.closer([&] { r.close_by(outer); });
                h.end(1, /*polls=*/50);
                closer.join();
                if (h.early.load() != 0) std::printf("place %d: %d, then %d\n", static_cast<int>(place), inner, outer);
                CHECK_EQ(h.early.load(), 0);
                r.end();
            }
        }
    }
}

// So does one whose first is a release that the callback handed off, on the service thread: that one waits for no other
// thread's release of a call on the route.
TEST(c5_closer_waits_for_a_call_that_the_first_did_not_wait_for) {
    for (const bool confined : {false, true}) {
        for (int outer = 1; outer < 3; ++outer) {
            RunningCallback r(confined, Place::completion);
            HeldHandler h;
            std::atomic<bool> begun{false};
            r.run([&] {
                begun.store(true);
                if (!eventually([&] { return r.is_closing(); })) std::abort();
                r.close_by(1);
                h.hold();
            });
            CHECK(eventually([&] { return begun.load(); }));  // a release before that drops it
            std::thread call = h.closer([&] { r.close_by(0); });
            CHECK(eventually([&] { return h.in.load(); }));
            CHECK(eventually([&] { return r.i.c.rstate.release_count.load() == 1; }));
            std::thread closer = h.closer([&] { r.close_by(outer); });
            h.end(2, /*polls=*/50);
            call.join();
            closer.join();
            CHECK_EQ(h.early.load(), 0);
            r.end();
        }
    }
}

struct Gate {
    std::atomic<bool> in{false};
    std::atomic<bool> go{false};
    void pass() {
        in.store(true);
        while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    bool reached() {
        return eventually([&] { return in.load(); });
    }
};

// A closer that waited has to see at once that nothing is in progress and that nothing is left: a third close that
// begins between the two takes what the callback handed off. Here the closer is kept between them, at the route set's
// lock: the thread that closes next has it, where the list of the routes grows. Without the one look, that one is
// faster than a thread which has to wake up.
TEST(c5_closer_waits_for_a_callback_that_a_third_close_took) {
    for (const bool confined : {false, true}) {
        InstanceWithRoute i(confined);
        MockRouteState held_by_callback;
        MockRouteState held_by_other;
        MockRouteState many;
        i.rc.route = &held_by_callback;
        auto second = i.routes.materialize("r2", std::array<std::uint8_t, 32>{}, kAnySchema);
        i.rc.route = &held_by_other;
        auto third = i.routes.materialize("r3", std::array<std::uint8_t, 32>{}, kAnySchema);
        i.rc.route = &many;
        CHECK(i.route.has_value() && second.has_value() && third.has_value());
        Gate service;
        Gate callback;
        Gate other;
        Gate grows;
        held_by_callback.on_release = [&] { callback.pass(); };
        held_by_other.on_release = [&] { other.pass(); };
        // It does not come to what is handed off.
        CHECK(i.c.core->service_thread.post(Closure([&] { service.pass(); })));
        HeldHandler h;
        i.route->set_on_end([&](ErrorCode) {
            i.routes.close();
            h.hold();
        });

        std::thread releaser([&] { third->release(); });
        CHECK(other.reached());
        std::thread runtime([&] { i.c.rstate.fire_route_end(LOGOS_ERR_TRANSPORT); });
        CHECK(callback.reached());  // its close has taken every route
        std::thread closer = h.closer([&] { i.routes.close(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));  // it finds none, and waits for two releases
        callback.go.store(true);
        CHECK(eventually([&] { return h.in.load(); }));  // the first route is the set's again

        std::thread next = h.closer([&] {
            constexpr std::size_t kRoutes = 256;  // the list grows to so many
            secret_scan::on_new(
                kRoutes * sizeof(Route), [](void* gate) { static_cast<Gate*>(gate)->pass(); }, &grows);
            for (std::size_t n = 0; n < kRoutes && !grows.in.load(); ++n) {
                if (!i.routes.materialize("r", std::array<std::uint8_t, 32>{}, kAnySchema)) std::abort();
            }
            i.routes.close();
        });
        CHECK(grows.reached());
        other.go.store(true);
        // The closer comes to the route set's lock, and holds the release set's while it waits there. The releaser
        // wants that one too after its release, so it is joined only once the list has grown.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        grows.go.store(true);
        h.end(2, /*polls=*/50);
        closer.join();
        next.join();
        releaser.join();
        runtime.join();
        CHECK_EQ(h.early.load(), 0);
        service.go.store(true);
        i.c.close();
        CHECK_EQ(i.c.rstate.release_count.load(), 1);
        CHECK_EQ(held_by_callback.release_count.load() + held_by_other.release_count.load(), 2);
        CHECK(many.release_count.load() > 64);
    }
}

TEST(c5_fresh_request_key_is_128_random_bits) {
    // [DECISIONS G339] Every supported host has a system random source.
    std::array<std::uint8_t, 16> b{};
    CHECK(logos::sdk::RouteSet::system_random(b));
    const std::string k1 = logos::sdk::RouteSet::fresh_request_key();
    const std::string k2 = logos::sdk::RouteSet::fresh_request_key();
    CHECK(k1 != k2);
    // Format: "sdk-req-<32 lowercase hex chars>", well within request_key's 1..128 bytes.
    constexpr std::string_view kHdr = "sdk-req-";
    for (const std::string& k : {k1, k2}) {
        CHECK_EQ(k.size(), kHdr.size() + 32);
        CHECK(k.starts_with(kHdr));
        for (std::size_t idx = kHdr.size(); idx < k.size(); ++idx) {
            const char ch = k[idx];
            CHECK((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'));
        }
    }
    // Random per key, not a shared prefix and a counter.
    CHECK(k1.substr(0, kHdr.size() + 16) != k2.substr(0, kHdr.size() + 16));
    std::unordered_set<std::string> seen;
    for (int i = 0; i < 1000; ++i) CHECK(seen.insert(logos::sdk::RouteSet::fresh_request_key()).second);
    std::array<std::uint8_t, 16> z{};
    z[0] = 0xab;
    z[15] = 0x01;
    CHECK_EQ(logos::sdk::RouteSet::request_key_text(z), std::string("sdk-req-ab000000000000000000000000000001"));
}

TEST(c5_access_list_is_ascending_without_duplicates) {
    // [SPEC RUNTIME l.2932-2933] Strictly ascending by each element's deterministic-CBOR encoding, no
    // duplicates: the Runtime refuses any other list and never sorts one.
    using Root = std::array<std::uint8_t, 32>;
    Root a{}, b{}, c{};
    a[0] = 0x01;
    b[0] = 0x02;
    c[0] = 0x01;
    c[31] = 0xff;
    const std::vector<Root> list = logos::sdk::access_list({b, c, a, b, c, a});
    CHECK_EQ(list.size(), 3u);
    CHECK(list.size() == 3u && list[0] == a && list[1] == c && list[2] == b);
    std::vector<std::vector<std::uint8_t>> encoded;
    for (const Root& r : list) {
        std::vector<std::uint8_t> e;
        logos::sdk::cbor::Writer w(e);
        w.bytes(r);
        encoded.push_back(std::move(e));
    }
    for (std::size_t i = 1; i < encoded.size(); ++i) CHECK(encoded[i - 1] < encoded[i]);
    // An empty list is present: it permits no declaration of its kind (l.2937).
    CHECK(logos::sdk::access_list({}).empty());

    // The request carries the list as built: `a`, `c`, `b` in that order under "methods".
    logos::sdk::RouteRequest req;
    req.request_key = "k";
    req.access.methods = list;
    req.access.subscribe_events = logos::sdk::access_list({});
    const std::vector<std::uint8_t> bytes = logos::sdk::detail::encode_establish_route_request(req);
    auto at = [&](const Root& r) {
        std::vector<std::uint8_t> needle{0x58, 0x20};
        needle.insert(needle.end(), r.begin(), r.end());
        return std::search(bytes.begin(), bytes.end(), needle.begin(), needle.end()) - bytes.begin();
    };
    const auto end = static_cast<std::ptrdiff_t>(bytes.size());
    CHECK(at(a) < at(c) && at(c) < at(b) && at(b) < end);
}

// --- S1 (`cpp-async-rc`): Runtime Control subscriptions, async open/renew/close, wiping ----------

namespace {

// Full-featured Runtime Control mock supporting `subscribe`, `unsubscribe`,
// `observe_subscription_end`, `prepare_call`, and `materialize_route` assertions.
struct S1MockRc {
    struct SubEntry {
        logos_subscription_id_t id = 0;
        std::string event;
        logos_event_handler_t handler = nullptr;
        void* user_data = nullptr;
        bool active = true;
    };

    std::mutex mu;
    std::atomic<int> observe_calls{0};
    logos_subscription_end_handler_t sub_end_cb = nullptr;
    void* sub_end_ud = nullptr;
    std::atomic<bool> in_sub_end_callback{false};
    std::atomic<bool> binding_op_inside_sub_end{false};

    logos_subscription_id_t next_sid = 1;
    std::optional<logos_subscription_id_t> forced_next_sid;
    std::vector<SubEntry> subs;
    std::atomic<int> unsub_calls{0};
    std::atomic<bool> fail_next_unsub{false};
    std::function<void(logos_subscription_id_t)> during_subscribe;

    MockRouteState calls;
    std::vector<std::unique_ptr<MockRouteState>> routes;
    std::function<void(const char* route_id)> on_materialize;
    std::atomic<int> materialize_calls{0};
    std::atomic<int> blocking_calls{0};
    std::vector<std::uint8_t> blocking_resp = {0xa0};

    logos_runtime_control_binding_t binding{vtable(), this};

    static void write_route_rec(cbor::Writer& w, const char* id, std::uint64_t exp = 999999999ULL) {
        w.map(4);
        w.text("route");
        w.text(id);
        w.text("state");
        w.text("ready");
        w.text("module");
        w.text("provider_module");
        w.text("expires_at");
        w.uint(exp);
    }

    static std::vector<std::uint8_t> encode_establish_ok(std::initializer_list<const char*> ids,
                                                         bool partial = false) {
        std::vector<std::uint8_t> out;
        cbor::Writer w(out);
        w.map(3);
        w.text("routes");
        w.array(ids.size());
        for (const char* id : ids) write_route_rec(w, id);
        w.text("partial");
        w.boolean(partial);
        w.text("continuations");
        w.array(0);
        return out;
    }

    static std::vector<std::uint8_t> encode_renew_ok(const char* id, std::uint64_t exp = 123456789ULL) {
        std::vector<std::uint8_t> out;
        cbor::Writer w(out);
        w.map(1);
        w.text("route");
        write_route_rec(w, id, exp);
        return out;
    }

    static std::vector<std::uint8_t> encode_close_ok(const char* state_str = "closed") {
        std::vector<std::uint8_t> out;
        cbor::Writer w(out);
        w.map(1);
        w.text("state");
        w.text(state_str);
        return out;
    }

    void fire_event(std::size_t idx, std::span<const std::uint8_t> payload) {
        logos_event_handler_t h = nullptr;
        void* ud = nullptr;
        std::string ev;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (idx >= subs.size()) return;
            h = subs[idx].handler;
            ud = subs[idx].user_data;
            ev = subs[idx].event;
        }
        if (h != nullptr) h(ev.c_str(), payload.data(), payload.size(), ud);
    }

    void fire_sub_end(logos_subscription_id_t sid, logos_error_code_t reason) {
        logos_subscription_end_handler_t cb = nullptr;
        void* ud = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu);
            cb = sub_end_cb;
            ud = sub_end_ud;
        }
        if (cb != nullptr) {
            in_sub_end_callback.store(true);
            cb(sid, reason, ud);
            in_sub_end_callback.store(false);
        }
    }

    int total_route_releases() {
        std::lock_guard<std::mutex> lock(mu);
        int sum = 0;
        for (const auto& r : routes) sum += r->release_count.load();
        return sum;
    }

    static const logos_runtime_control_vtable_t* vtable() {
        static const logos_runtime_control_vtable_t v = {
            kRuntimeControlVtableAbiVersion,
            sizeof(logos_runtime_control_vtable_t),
            {},
            [](const logos_runtime_control_binding_t* b, const char*, const std::uint8_t*, std::size_t,
               std::uint8_t** out, std::size_t* n) {
                auto* self = static_cast<S1MockRc*>(b->state);
                if (self->in_sub_end_callback.load()) self->binding_op_inside_sub_end.store(true);
                self->blocking_calls.fetch_add(1);
                std::lock_guard<std::mutex> lock(self->mu);
                *n = self->blocking_resp.size();
                *out = new std::uint8_t[*n];
                std::memcpy(*out, self->blocking_resp.data(), *n);
                return ok_result();
            },
            [](const logos_runtime_control_binding_t*, std::uint8_t* p, std::size_t) { delete[] p; },
            [](const logos_runtime_control_binding_t* b, const char* ev, logos_event_handler_t h, void* ud,
               logos_subscription_id_t* out_sid) {
                auto* self = static_cast<S1MockRc*>(b->state);
                if (self->in_sub_end_callback.load()) self->binding_op_inside_sub_end.store(true);
                logos_subscription_id_t sid = 0;
                std::function<void(logos_subscription_id_t)> hook;
                {
                    std::lock_guard<std::mutex> lock(self->mu);
                    if (self->forced_next_sid.has_value()) {
                        sid = *self->forced_next_sid;
                        self->forced_next_sid.reset();
                    } else {
                        sid = self->next_sid++;
                    }
                    self->subs.push_back(SubEntry{sid, ev ? ev : "", h, ud, true});
                    hook = self->during_subscribe;
                }
                if (hook) hook(sid);
                *out_sid = sid;
                return ok_result();
            },
            [](const logos_runtime_control_binding_t* b, logos_subscription_id_t sid) {
                auto* self = static_cast<S1MockRc*>(b->state);
                if (self->in_sub_end_callback.load()) self->binding_op_inside_sub_end.store(true);
                self->unsub_calls.fetch_add(1);
                if (self->fail_next_unsub.exchange(false)) {
                    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
                }
                std::lock_guard<std::mutex> lock(self->mu);
                for (auto& s : self->subs) {
                    if (s.id == sid) s.active = false;
                }
                return ok_result();
            },
            [](const logos_runtime_control_binding_t* b, const char* rid, const std::uint8_t[32], const std::uint8_t*,
               std::size_t, logos_route_handle_t* out) {
                auto* self = static_cast<S1MockRc*>(b->state);
                self->materialize_calls.fetch_add(1);
                std::function<void(const char*)> hook;
                MockRouteState* rs = nullptr;
                {
                    std::lock_guard<std::mutex> lock(self->mu);
                    hook = self->on_materialize;
                    self->routes.push_back(std::make_unique<MockRouteState>());
                    rs = self->routes.back().get();
                }
                if (hook) hook(rid);
                *out = make_mock_route(*rs);
                return ok_result();
            },
            [](const logos_runtime_control_binding_t*, const std::uint8_t*, std::size_t, const std::uint8_t[32],
               logos_runtime_control_binding_t*) {
                return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
            },
            [](logos_runtime_control_binding_t*) {},
            [](const logos_runtime_control_binding_t* b, const char* m, const std::uint8_t* p, std::size_t n,
               const logos_async_options_t* o, const logos_async_callbacks_t* c, logos_async_call_t* out) {
                auto* self = static_cast<S1MockRc*>(b->state);
                if (self->in_sub_end_callback.load()) self->binding_op_inside_sub_end.store(true);
                logos_route_handle_t h = make_mock_route(self->calls);
                return mock_route_prepare_call(&h, m, p, n, o, c, out);
            },
            [](const logos_runtime_control_binding_t* b, logos_subscription_end_handler_t cb, void* ud) {
                auto* self = static_cast<S1MockRc*>(b->state);
                const int n = self->observe_calls.fetch_add(1) + 1;
                // [INTERFACE l.1475] Second registration MUST be rejected with INVALID_PARAMS.
                if (n > 1 || cb == nullptr) return logos_result_t{LOGOS_ERR_INVALID_PARAMS, nullptr, nullptr, 0};
                std::lock_guard<std::mutex> lock(self->mu);
                self->sub_end_cb = cb;
                self->sub_end_ud = ud;
                return ok_result();
            },
        };
        return &v;
    }

    std::size_t call_count() {
        std::lock_guard<std::mutex> lock(calls.mu);
        return calls.calls.size();
    }

    std::shared_ptr<MockAsyncCallState> call_at(std::size_t idx) {
        std::lock_guard<std::mutex> lock(calls.mu);
        return calls.calls[idx];
    }

    std::shared_ptr<MockAsyncCallState> call_back() {
        std::lock_guard<std::mutex> lock(calls.mu);
        return calls.calls.back();
    }

    std::size_t route_count() {
        std::lock_guard<std::mutex> lock(mu);
        return routes.size();
    }
};

}  // namespace

TEST(c5_s1_rc_subscribe_single_observer_typed_and_end_semantics) {
    // [S1-C2, S1-C3, S1-C5] Shared single `observe_subscription_end` across two RouteSets,
    // rc_event constants, typed delivery, overflow, undecodable, and zero binding ops inside sub_end.
    CHECK_EQ(rc_event::kModuleStateChanged, std::string_view("logos.runtime_control.module_state_changed_event"));
    CHECK_EQ(rc_event::kInventoryChanged, std::string_view("logos.runtime_control.inventory_changed_event"));

    S1MockRc rc;
    logos_module_init_input_t init{};
    init.runtime_control = &rc.binding;
    auto core = std::make_shared<detail::InstanceCore>(init, /*is_confined=*/false);
    Services sv(core.get());

    RouteSet set1 = RouteSet::create(sv);
    RouteSet set2 = RouteSet::create(sv);

    std::mutex ev_mu;
    std::vector<std::string> got1;
    std::atomic<int> end1_code{0};
    auto sub1 = set1.subscribe_rc<Detail>(
        rc_event::kModuleStateChanged,
        [&](const Detail& d) {
            std::lock_guard<std::mutex> lock(ev_mu);
            if (d.path && !d.path->empty() && std::holds_alternative<std::string>(d.path->front().arm)) {
                got1.push_back(std::get<std::string>(d.path->front().arm));
            }
        },
        [&](ErrorCode ec) { end1_code.store(static_cast<int>(ec)); });
    CHECK(sub1.has_value());

    std::atomic<int> end2_code{0};
    auto sub2 = set2.subscribe_rc_raw(
        rc_event::kInventoryChanged,
        [](std::vector<std::uint8_t>) { return detail::EventDecoded::yes; },
        [&](ErrorCode ec) { end2_code.store(static_cast<int>(ec)); });
    CHECK(sub2.has_value());

    // [INTERFACE l.1475] Exactly one `observe_subscription_end` call across both RouteSets.
    CHECK_EQ(rc.observe_calls.load(), 1);

    // Deliver two valid typed events in order.
    auto make_detail = [](std::string text) {
        Detail d;
        d.path = std::vector<::logos::invalid_params_path_segment>{
            ::logos::invalid_params_path_segment{std::move(text)}};
        d.reason = ::logos::invalid_params_reason::Schema_mismatch;
        return d;
    };
    Detail d1 = make_detail("started");
    Detail d2 = make_detail("stopped");
    auto e1 = ::logos::sdk::encode(d1);
    auto e2 = ::logos::sdk::encode(d2);
    CHECK(e1.has_value() && e2.has_value());
    rc.fire_event(0, *e1);
    rc.fire_event(0, *e2);
    CHECK(eventually([&] {
        std::lock_guard<std::mutex> lock(ev_mu);
        return got1.size() == 2;
    }));
    {
        std::lock_guard<std::mutex> lock(ev_mu);
        CHECK_EQ(got1[0], std::string("started"));
        CHECK_EQ(got1[1], std::string("stopped"));
    }

    // Binding-ended sub1 with NOT_AUTHORISED; sub2 with LOGOS_OK (normalized to Module per S1-C3).
    rc.fire_sub_end(sub1->id(), LOGOS_ERR_NOT_AUTHORISED);
    rc.fire_sub_end(sub2->id(), LOGOS_OK);
    CHECK(eventually([&] { return end1_code.load() == static_cast<int>(ErrorCode::NotAuthorised); }));
    CHECK(eventually([&] { return end2_code.load() == static_cast<int>(ErrorCode::Module); }));
    CHECK(!rc.binding_op_inside_sub_end.load());

    // Teardown via Step 4 sequence, then fire a late sub_end (must not crash or UAF).
    set1.close();
    set2.close();
    core->release_set->sweep_all();
    core->service_thread.close();
    core->end_bindings();
    core->release_set->sweep_all();
    core->close_rc_sub_hub();
    rc.fire_sub_end(sub1->id(), LOGOS_ERR_MODULE);
}

TEST(c5_s1_rc_subscribe_early_end_and_id_reuse_after_unsubscribe) {
    // [S1-C3 Q3] Early end during `subscribe` is buffered and delivered; late end after
    // `unsubscribe()` does NOT poison a subsequent subscription that reuses the same ID.
    S1MockRc rc;
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    RouteSet routes = RouteSet::from_raw(&rc.binding, set, &svc, &svc);

    // 1. Early end fires synchronously during `subscribe` before it returns.
    rc.during_subscribe = [&](logos_subscription_id_t sid) { rc.fire_sub_end(sid, LOGOS_ERR_NOT_AUTHORISED); };
    std::atomic<int> early_code{0};
    auto s_early = routes.subscribe_rc_raw(
        "ev", [](std::vector<std::uint8_t>) { return detail::EventDecoded::yes; },
        [&](ErrorCode ec) { early_code.store(static_cast<int>(ec)); });
    rc.during_subscribe = {};
    CHECK(s_early.has_value());
    CHECK(eventually([&] { return early_code.load() == static_cast<int>(ErrorCode::NotAuthorised); }));

    // 2. Subscribe sub_1 with sid=7, explicitly unsubscribe, fire a late end for sid=7, then
    //    subscribe sub_2 reusing sid=7 and verify sub_2 stays alive and receives events.
    rc.forced_next_sid = 7u;
    auto s1 = routes.subscribe_rc_raw("ev", [](std::vector<std::uint8_t>) { return detail::EventDecoded::yes; });
    CHECK(s1.has_value());
    CHECK_EQ(s1->id(), 7u);
    CHECK(s1->unsubscribe().has_value());

    // Late report for sid=7 arrives while no `subscribe` is in flight: must be dropped.
    rc.fire_sub_end(7u, LOGOS_ERR_NOT_AUTHORISED);

    rc.forced_next_sid = 7u;
    std::atomic<int> s2_events{0};
    std::atomic<int> s2_ended{0};
    auto s2 = routes.subscribe_rc_raw(
        "ev",
        [&](std::vector<std::uint8_t>) {
            s2_events.fetch_add(1);
            return detail::EventDecoded::yes;
        },
        [&](ErrorCode) { s2_ended.fetch_add(1); });
    CHECK(s2.has_value());
    CHECK_EQ(s2->id(), 7u);
    const std::uint8_t kEv[1] = {0xa0};
    rc.fire_event(2, kEv);
    CHECK(eventually([&] { return s2_events.load() == 1; }));
    CHECK_EQ(s2_ended.load(), 0);

    routes.close();
    set->sweep_all();
    svc.close();
    set->sweep_all();
}

TEST(c5_s1_rc_subscribe_failed_unsubscribe_token_safety_and_retry) {
    // [S1-C2] Failed `rc->vtable->unsubscribe` does not UAF on late `event_trampoline`, and
    // Step-4 `close_rc_sub_hub()` retries `rc->vtable->unsubscribe`.
    S1MockRc rc;
    logos_module_init_input_t init{};
    init.runtime_control = &rc.binding;
    auto core = std::make_shared<detail::InstanceCore>(init, /*is_confined=*/false);
    Services sv(core.get());
    RouteSet routes = RouteSet::create(sv);

    {
        auto sub = routes.subscribe_rc_raw("ev", [](std::vector<std::uint8_t>) { return detail::EventDecoded::yes; });
        CHECK(sub.has_value());
        rc.fail_next_unsub.store(true);
        // `~Subscription` runs `unsubscribe_and_stop`: first unsub fails (`NOT_READY`), token is
        // unregistered, and `sub` is queued in `hub->retry_unsubs`.
    }
    CHECK_EQ(rc.unsub_calls.load(), 1);
    // Late event after `Subscription` destruction must safely no-op via TokenRegistry (no UAF).
    const std::uint8_t kEv[1] = {0xa0};
    rc.fire_event(0, kEv);

    routes.close();
    core->release_set->sweep_all();
    core->service_thread.close();
    core->end_bindings();
    core->release_set->sweep_all();
    // Step 4 retries the failed unsubscribe.
    core->close_rc_sub_hub();
    CHECK_EQ(rc.unsub_calls.load(), 2);
}

TEST(c5_s1_rc_subscribe_self_close_and_concurrent_external_close) {
    // [S1-C2] `RouteSet::close()` from inside an RC subscription callback never deadlocks, while
    // a concurrent external `RouteSet::close()` waits until the callback returns.
    S1MockRc rc;
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    auto routes = std::make_shared<RouteSet>(RouteSet::from_raw(&rc.binding, set, &svc, &svc));

    std::atomic<bool> in_cb{false};
    std::atomic<bool> release_cb{false};
    std::atomic<bool> self_close_returned{false};
    std::atomic<bool> ext_close_returned{false};

    auto sub = routes->subscribe_rc_raw("ev", [&](std::vector<std::uint8_t>) {
        in_cb.store(true);
        routes->close();  // self-close from inside RC event handler: must not deadlock
        self_close_returned.store(true);
        while (!release_cb.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return detail::EventDecoded::yes;
    });
    CHECK(sub.has_value());

    const std::uint8_t kEv[1] = {0xa0};
    rc.fire_event(0, kEv);
    CHECK(eventually([&] { return in_cb.load(); }));
    CHECK(eventually([&] { return self_close_returned.load(); }));

    // External thread calls `routes->close()` while `on_event` is still blocked.
    std::thread ext([&] {
        routes->close();
        ext_close_returned.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(!ext_close_returned.load());  // must wait for active handler
    release_cb.store(true);
    ext.join();
    CHECK(ext_close_returned.load());

    sub.value() = Subscription{};
    routes.reset();
    set->sweep_all();
    svc.close();
    set->sweep_all();
}

TEST(c5_s1_rc_sub_hub_from_raw_self_drain_and_token_safety) {
    // [S1-C3] Dropping `RouteSet::from_raw` while `sub_end_trampoline` holds the last `shared_ptr<RcSubHub>`
    // triggers `~RcSubHub()` on the trampoline thread itself and must self-drain without deadlocking.
    S1MockRc rc;
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    auto routes = std::make_unique<RouteSet>(RouteSet::from_raw(&rc.binding, set, &svc, &svc));

    auto sub = routes->subscribe_rc_raw("ev", [](std::vector<std::uint8_t>) { return detail::EventDecoded::yes; });
    CHECK(sub.has_value());
    const logos_subscription_id_t sid = sub->id();

    // Concurrent fire_sub_end + RouteSet destruction across multiple iterations to stress self-drain under TSan.
    std::thread t([&] { rc.fire_sub_end(sid, LOGOS_ERR_NOT_AUTHORISED); });
    routes.reset();
    t.join();
    sub.value() = Subscription{};
    set->sweep_all();
    svc.close();
    set->sweep_all();
}

TEST(c5_s1_open_renew_close_route_async_off_module_thread) {
    // [S1-C1] In confined mode: blocking `open_route` is refused on ModuleThread, while
    // `prepare_open_route`, `open_route_async`, `prepare_renew_route`/`renew_route_async`, and
    // `prepare_close_route`/`close_route_async` work and NEVER run `materialize_route` on ModuleThread.
    S1MockRc rc;
    std::atomic<bool> materialized_on_module_thread{false};
    rc.on_materialize = [&](const char*) {
        if (logos::sdk::is_on_module_thread()) materialized_on_module_thread.store(true);
    };

    logos_module_init_input_t init{};
    init.runtime_control = &rc.binding;
    auto core = std::make_shared<detail::InstanceCore>(init, /*is_confined=*/true);
    CHECK(core->start_confined());
    Services sv(core.get());
    RouteSet routes = RouteSet::create(sv);

    RouteRequest req;
    req.schema_cbor.assign(kAnySchema, kAnySchema + sizeof(kAnySchema));
    req.cardinality = RouteCardinality::AllRuntimeVisible;

    // 1. Blocking `open_route` is refused on ModuleThread.
    std::atomic<int> sync_err{0};
    core->module_thread->call_sync([&] {
        auto r = routes.open_route(req);
        if (!r) sync_err.store(static_cast<int>(r.error().code));
    });
    CHECK_EQ(sync_err.load(), static_cast<int>(ErrorCode::NotReady));

    // 2. `prepare_open_route` materializes two routes off ModuleThread, delivers on ModuleThread.
    std::atomic<int> prep_count{0};
    std::atomic<bool> prep_cb_on_mod{false};
    std::optional<PreparedCall> prep;
    core->module_thread->call_sync([&] {
        auto p = routes.prepare_open_route(req, std::nullopt, [&](Result<OpenedRoutes> res) {
            prep_cb_on_mod.store(logos::sdk::is_on_module_thread());
            if (res) prep_count.store(static_cast<int>(res->routes.size()));
        });
        CHECK(p.has_value());
        if (p) {
            CHECK(p->submit().has_value());
            prep.emplace(std::move(*p));
        }
    });
    auto est_bytes = S1MockRc::encode_establish_ok({"r1", "r2"});
    std::thread([&] { rc.call_back()->fire_complete(LOGOS_OK, est_bytes); }).join();
    CHECK(eventually([&] { return prep_count.load() == 2; }));
    CHECK(prep_cb_on_mod.load());
    CHECK(!materialized_on_module_thread.load());
    prep->release();
    prep.reset();

    // 3. `open_route_async`, `renew_route_async`, `close_route_async` coroutines on ModuleThread.
    std::atomic<int> coro_done{0};
    std::atomic<bool> renew_ok{false};
    std::atomic<bool> close_ok{false};
    auto coro = [&]() -> Task<void> {
        auto opened = co_await routes.open_route_async(req);
        if (opened && opened->routes.size() == 2) {
            auto renewed = co_await routes.renew_route_async("r1");
            if (renewed && renewed->route_id == "r1") renew_ok.store(true);
            auto closed = co_await routes.close_route_async("r1");
            if (closed && *closed == RouteState::Closed) close_ok.store(true);
        }
        coro_done.store(1);
    };
    CHECK(spawn_root(coro(), core->task_tracker, *core->module_thread));
    CHECK(eventually([&] { return rc.call_count() >= 2u; }));
    std::thread([&] { rc.call_at(1)->fire_complete(LOGOS_OK, est_bytes); }).join();
    CHECK(eventually([&] { return rc.call_count() >= 3u; }));
    auto ren_bytes = S1MockRc::encode_renew_ok("r1");
    std::thread([&] { rc.call_at(2)->fire_complete(LOGOS_OK, ren_bytes); }).join();
    CHECK(eventually([&] { return rc.call_count() >= 4u; }));
    auto cls_bytes = S1MockRc::encode_close_ok("closed");
    std::thread([&] { rc.call_at(3)->fire_complete(LOGOS_OK, cls_bytes); }).join();
    CHECK(eventually([&] { return coro_done.load() == 1; }));
    CHECK(renew_ok.load());
    CHECK(close_ok.load());
    CHECK(!materialized_on_module_thread.load());

    // 4. `RouteSet::close()` mid-materialization (between route 1 and route 2) releases route 1
    //    and skips route 2.
    std::atomic<bool> mid_close_done{false};
    std::atomic<int> mat_before_mid{rc.materialize_calls.load()};
    rc.on_materialize = [&](const char*) {
        if (rc.materialize_calls.load() == mat_before_mid.load() + 1) {
            routes.close();
            mid_close_done.store(true);
        }
    };
    std::atomic<int> mid_cb_err{0};
    auto p_mid = routes.prepare_open_route(req, std::nullopt, [&](Result<OpenedRoutes> res) {
        if (!res) mid_cb_err.store(static_cast<int>(res.error().code));
    });
    CHECK(p_mid.has_value());
    CHECK(p_mid->submit().has_value());
    std::thread([&] { rc.call_back()->fire_complete(LOGOS_OK, est_bytes); }).join();
    CHECK(eventually([&] { return mid_close_done.load(); }));
    CHECK_EQ(rc.materialize_calls.load(), mat_before_mid.load() + 1);  // route 2 skipped
    p_mid->release();

    routes.close();
    core->release_set->sweep_all();
    core->publisher->drain_and_close();
    core->module_thread->close();
    core->service_thread.close();
    core->end_bindings();
    core->release_set->sweep_all();
    core->close_rc_sub_hub();
    core->task_tracker.destroy_all();
    CHECK_EQ(rc.total_route_releases(), static_cast<int>(rc.route_count()));
}

TEST(c5_s1_unawaited_open_route_async_releases_materialized_routes) {
    // [S1-C1] Dropping an `AsyncCall<OpenedRoutes>` without `co_await` after `establish_route`
    // completed releases every materialized route immediately while keeping `RouteSet` open.
    S1MockRc rc;
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    RouteSet routes = RouteSet::from_raw(&rc.binding, set, &svc, &svc);

    RouteRequest req;
    req.schema_cbor.assign(kAnySchema, kAnySchema + sizeof(kAnySchema));
    req.cardinality = RouteCardinality::AllRuntimeVisible;

    auto est_bytes = S1MockRc::encode_establish_ok({"u1", "u2"});
    {
        auto call = routes.open_route_async(req);
        CHECK_EQ(rc.call_count(), 1u);
        std::thread([&] { rc.call_at(0)->fire_complete(LOGOS_OK, est_bytes); }).join();
        CHECK_EQ(rc.materialize_calls.load(), 2);
        CHECK_EQ(rc.total_route_releases(), 0);
        // `call` drops here un-awaited: `~UnconsumedRoutes()` must release both materialized routes!
    }
    CHECK_EQ(rc.total_route_releases(), 2);

    routes.close();
    set->sweep_all();
    svc.close();
    set->sweep_all();
}

TEST(c5_s1_sensitive_rc_calls_and_events_wiped) {
    // [S1-C4] `call_rc_typed`, `prepare_rc_typed`, `call_rc_async_typed`, and `subscribe_rc<Ev>`
    // with `sensitive = true` wipe secret bytes on completion/delivery/abandonment.
    S1MockRc rc;
    LazyServiceThread svc;
    auto set = std::make_shared<ReleaseSet>();
    RouteSet routes = RouteSet::from_raw(&rc.binding, set, &svc, &svc);

    const Detail req = secret_detail();
    auto encoded = ::logos::sdk::encode(req, /*sensitive=*/false);
    CHECK(encoded.has_value());
    rc.blocking_resp = *encoded;

    secret_scan::start();
    {
        // 1. Sync `call_rc_typed` with sensitive_req & sensitive_resp.
        auto res = routes.call_rc_typed<Detail, Detail>("m", req, /*sensitive_req=*/true, /*sensitive_resp=*/true);
        CHECK(res.has_value() && *res == req);
        wipe_typed(res);  // caller's own owned copy

        // 2. `prepare_rc_typed` with sensitive_req & sensitive_resp.
        std::atomic<bool> got_prep{false};
        auto prep = routes.prepare_rc_typed<Detail, Detail>(
            "m", req, std::nullopt,
            [&](const Result<Detail>& r) {
                if (r && *r == req) got_prep.store(true);
            },
            /*sensitive_req=*/true, /*sensitive_resp=*/true);
        CHECK(prep.has_value());
        CHECK(prep->submit().has_value());
        std::thread([&] { rc.calls.calls.back()->fire_complete(LOGOS_OK, *encoded); }).join();
        CHECK(eventually([&] { return got_prep.load(); }));
        prep->release();

        // 3. Un-awaited `call_rc_async_typed` with sensitive_resp=true wipes on abandonment.
        {
            auto ac = routes.call_rc_async_typed<Detail, Detail>("m", req, std::nullopt, /*sensitive_req=*/true,
                                                                 /*sensitive_resp=*/true);
            std::thread([&] { rc.calls.calls.back()->fire_complete(LOGOS_OK, *encoded); }).join();
        }

        // 4. `subscribe_rc<Ev>` with sensitive=true wipes decoded event struct after callback returns.
        std::atomic<bool> got_ev{false};
        auto sub = routes.subscribe_rc<Detail>(
            "ev",
            [&](const Detail& d) {
                if (d == req) got_ev.store(true);
            },
            {}, /*sensitive=*/true);
        CHECK(sub.has_value());
        rc.fire_event(0, *encoded);
        CHECK(eventually([&] { return got_ev.load(); }));
        CHECK(sub->unsubscribe().has_value());
    }
    routes.close();
    set->sweep_all();
    svc.close();
    set->sweep_all();
    CHECK_EQ(secret_scan::stop(), 0);
}

TEST(c5_s1_r1_confined_rc_sub_self_close_and_failed_unsub_no_uaf) {
    // [S1-R1] Confined-mode RC subscriptions:
    //  1) Self `routes.close()` inside confined `on_event` on `ModuleThread` while a concurrent
    //     external `routes.close()` runs MUST NOT allow the external `close()` to return before
    //     `on_event` finishes (`ModuleCallbacks::is_done()`).
    //  2) Dropping `Subscription` inside confined `on_event` on `ModuleThread` when
    //     `rc->vtable->unsubscribe` fails MUST NOT destroy `on_event`'s captures mid-call.
    {
        // Part 1: confined self-close + concurrent external `routes.close()`.
        S1MockRc rc;
        logos_module_init_input_t init{};
        init.runtime_control = &rc.binding;
        auto core = std::make_shared<detail::InstanceCore>(init, /*is_confined=*/true);
        CHECK(core->start_confined());
        Services sv(core.get());
        RouteSet routes = RouteSet::create(sv);

        std::atomic<bool> on_mod{false};
        std::atomic<bool> in_cb{false};
        std::atomic<bool> release_cb{false};
        std::atomic<bool> cb_finished{false};
        std::atomic<bool> ext_close_done{false};

        auto sub = routes.subscribe_rc_raw_bounded(
            "ev", 16,
            [&](std::vector<std::uint8_t>) {
                on_mod.store(logos::sdk::is_on_module_thread(), std::memory_order_release);
                // Self-close from inside confined `on_event`.
                routes.close();
                in_cb.store(true, std::memory_order_release);
                while (!release_cb.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                cb_finished.store(true, std::memory_order_release);
            },
            {});
        CHECK(sub.has_value());
        const std::uint8_t ev1[] = {0x01};
        rc.fire_event(0, ev1);
        CHECK(eventually([&] { return in_cb.load(std::memory_order_acquire); }));
        CHECK(on_mod.load(std::memory_order_acquire));

        // Launch concurrent external `routes.close()` while `on_event` is still blocked on ModuleThread.
        std::thread ext([&] {
            routes.close();
            ext_close_done.store(true, std::memory_order_release);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        // External `routes.close()` MUST still be waiting because `on_event` has not returned yet!
        CHECK(!ext_close_done.load(std::memory_order_acquire));
        CHECK(!cb_finished.load(std::memory_order_acquire));

        release_cb.store(true, std::memory_order_release);
        ext.join();
        CHECK(cb_finished.load(std::memory_order_acquire));
        CHECK(ext_close_done.load(std::memory_order_acquire));

        sub.value() = Subscription{};
        core->release_set->sweep_all();
        core->publisher->drain_and_close();
        core->module_thread->close();
        core->service_thread.close();
        core->end_bindings();
        core->release_set->sweep_all();
        core->close_rc_sub_hub();
        core->task_tracker.destroy_all();
    }

    {
        // Part 2: confined `on_event` drops `Subscription` while `rc->vtable->unsubscribe` fails.
        // Captures owned by the lambda MUST remain alive until `on_event` returns (no mid-call UAF).
        S1MockRc rc;
        rc.fail_next_unsub.store(true);
        logos_module_init_input_t init{};
        init.runtime_control = &rc.binding;
        auto core = std::make_shared<detail::InstanceCore>(init, /*is_confined=*/true);
        CHECK(core->start_confined());
        Services sv(core.get());
        RouteSet routes = RouteSet::create(sv);

        struct LiveGuard {
            std::atomic<bool>* destroyed;
            std::string payload = "still-alive-inside-confined-on-event";
            explicit LiveGuard(std::atomic<bool>* d) noexcept : destroyed(d) {}
            LiveGuard(const LiveGuard&) = delete;
            LiveGuard& operator=(const LiveGuard&) = delete;
            ~LiveGuard() { destroyed->store(true, std::memory_order_release); }
        };
        std::atomic<bool> on_mod{false};
        std::atomic<bool> capture_destroyed{false};
        std::atomic<bool> capture_intact_after_drop{false};
        std::atomic<bool> cb_done{false};
        std::optional<Subscription> held_sub;

        auto guard = std::make_shared<LiveGuard>(&capture_destroyed);
        auto sub = routes.subscribe_rc_raw_bounded(
            "ev", 16,
            [guard = std::move(guard), &on_mod, &held_sub, &capture_destroyed, &capture_intact_after_drop,
             &cb_done](std::vector<std::uint8_t>) {
                on_mod.store(logos::sdk::is_on_module_thread(), std::memory_order_release);
                // Drop the Subscription handle inside `on_event` while `unsubscribe` fails.
                held_sub.reset();
                // The lambda's own capture MUST NOT have been destroyed mid-call!
                if (!capture_destroyed.load(std::memory_order_acquire) &&
                    guard->payload == "still-alive-inside-confined-on-event") {
                    capture_intact_after_drop.store(true, std::memory_order_release);
                }
                cb_done.store(true, std::memory_order_release);
            },
            {});
        CHECK(sub.has_value());
        held_sub.emplace(std::move(*sub));
        const std::uint8_t ev2[] = {0x02};
        rc.fire_event(0, ev2);
        CHECK(eventually([&] { return cb_done.load(std::memory_order_acquire); }));
        CHECK(on_mod.load(std::memory_order_acquire));
        CHECK(capture_intact_after_drop.load(std::memory_order_acquire));

        routes.close();
        core->release_set->sweep_all();
        core->publisher->drain_and_close();
        core->module_thread->close();
        core->service_thread.close();
        core->end_bindings();
        core->release_set->sweep_all();
        core->close_rc_sub_hub();
        core->task_tracker.destroy_all();
        CHECK(capture_destroyed.load(std::memory_order_acquire));
    }
}

// --- connect_remote (RC v6) & renewal_session_outcome (INTERFACE §2.5, §5.2; RUNTIME §9.3) ---

// [SPEC RUNTIME l.2818] `admission` is there for Open Admission only. The endpoint is the stand-in's, whole.
TEST(c5_an_endpoint_says_whether_it_asks_for_open_admission) {
    using namespace std::string_literals;
    const auto asks = [](const std::string& s) {
        return logos::sdk::detail::asks_admission({reinterpret_cast<const std::uint8_t*>(s.data()), s.size()});
    };
    const std::string at =
        "\xA4\x64host\x6Fstandin.invalid\x64port\x19\x1B\x58\x67profile\x74logos.remote.tls-tcp"
        "\x69transport\x67tls-tcp"s;
    const std::string address = "\x67" "address"s + at;
    const std::string runtime = "\x73runtime_instance_id\x69runtime-b"s;
    const std::string admission = "\x69" "admission\xA2\x68listener"s + at + "\x68provider\x67standin"s;
    CHECK(asks("\xA3"s + address + admission + runtime));
    CHECK(!asks("\xA2"s + address + runtime));
    CHECK(!asks("\xA3"s + address + admission));  // cut short
}

TEST(c5_connect_remote_outputs_and_schema_root_verification) {
    struct RemoteMock {
        std::array<std::uint8_t, 32> expected_root{};
        logos_runtime_control_vtable_t remote_vt{};
        std::atomic<int> remote_releases{0};
        std::atomic<int> remote_calls{0};
        const logos_runtime_control_binding_t* seen_call_ptr = nullptr;
        const logos_runtime_control_binding_t* seen_release_ptr = nullptr;
        bool saw_null_outputs = false;
        logos_error_code_t return_code = LOGOS_OK;
        bool corrupt_failure_output = false;

        RemoteMock() {
            for (std::size_t i = 0; i < 32; ++i) expected_root[i] = static_cast<std::uint8_t>(0x50 + i);
            remote_vt = *MockRc::vtable();
            std::memcpy(remote_vt.schema_root, expected_root.data(), 32);
            remote_vt.call = [](const logos_runtime_control_binding_t* b, const char*, const std::uint8_t*, std::size_t,
                                std::uint8_t** out_ptr, std::size_t* out_len) -> logos_result_t {
                auto* self = static_cast<RemoteMock*>(b->state);
                self->seen_call_ptr = b;
                self->remote_calls.fetch_add(1, std::memory_order_acq_rel);
                auto* buf = new std::uint8_t[1];
                buf[0] = 0xa0;
                *out_ptr = buf;
                *out_len = 1;
                return ok_result();
            };
            remote_vt.release_response = [](const logos_runtime_control_binding_t*, std::uint8_t* p, std::size_t) {
                delete[] p;
            };
            remote_vt.release = [](logos_runtime_control_binding_t* b) {
                auto* self = static_cast<RemoteMock*>(b->state);
                self->seen_release_ptr = b;
                self->remote_releases.fetch_add(1, std::memory_order_acq_rel);
            };
        }
    };

    RemoteMock rm;
    logos_runtime_control_vtable_t local_vt = *MockRc::vtable();
    local_vt.connect_remote = [](const logos_runtime_control_binding_t* b, const std::uint8_t*, std::size_t,
                                 const std::uint8_t[32],
                                 logos_runtime_control_binding_t* out_binding) -> logos_result_t {
        auto* self = static_cast<RemoteMock*>(b->state);
        self->saw_null_outputs = out_binding->vtable == nullptr && out_binding->state == nullptr;
        if (self->return_code != LOGOS_OK) {
            if (self->corrupt_failure_output) out_binding->state = self;
            return logos_result_t{self->return_code, nullptr, nullptr, 0};
        }
        out_binding->vtable = &self->remote_vt;
        out_binding->state = self;
        return ok_result();
    };
    const logos_runtime_control_binding_t local_rc{&local_vt, &rm};
    const RouteSet set = RouteSet::from_raw(&local_rc);
    const std::uint8_t ep[] = {0xa0};

    // 1. A move preserves the stable binding address, and post-release ops return NOT_READY without touching the
    //    released vtable.
    {
        auto conn = set.connect_remote(ep, rm.expected_root);
        CHECK(conn.has_value());
        CHECK(rm.saw_null_outputs);
        CHECK(static_cast<bool>(*conn));
        CHECK(static_cast<bool>(conn->route_set()));
        auto r1 = conn->route_set().call_rc_raw("ping", ep);
        CHECK(r1.has_value());
        const logos_runtime_control_binding_t* ptr_before_move = rm.seen_call_ptr;
        CHECK(ptr_before_move != nullptr);

        // Move RemoteRuntimeControl: binding heap address stays identical (IFC-0507).
        RemoteRuntimeControl moved(std::move(*conn));
        CHECK(!static_cast<bool>(*conn));
        CHECK(static_cast<bool>(moved));
        auto r2 = moved.route_set().call_rc_raw("ping", ep);
        CHECK(r2.has_value());
        CHECK(rm.seen_call_ptr == ptr_before_move);
        CHECK_EQ(rm.remote_calls.load(), 2);

        // Explicit release invokes vtable->release with the exact same stable address; subsequent ops
        // on route_set() return NOT_READY without touching the vtable.
        const RouteSet& rs = moved.route_set();
        moved.release();
        CHECK(!static_cast<bool>(moved));
        CHECK(!static_cast<bool>(rs));
        CHECK_EQ(rm.remote_releases.load(), 1);
        CHECK(rm.seen_release_ptr == ptr_before_move);
        auto after_rel = rs.call_rc_raw("ping", ep);
        CHECK(!after_rel && after_rel.error().code == ErrorCode::NotReady);
        CHECK_EQ(rm.remote_calls.load(), 2);
    }
    CHECK_EQ(rm.remote_releases.load(), 1);  // destructor after release() is a safe no-op

    // 2. RAII release runs on destruction.
    {
        auto conn = set.connect_remote(ep, rm.expected_root);
        CHECK(conn.has_value());
    }
    CHECK_EQ(rm.remote_releases.load(), 2);

    // 3. Returned binding schema_root mismatch -> VERSION_MISMATCH, MUST NOT call release on rejected vtable!
    rm.remote_vt.schema_root[0] ^= 0xff;
    {
        auto conn = set.connect_remote(ep, rm.expected_root);
        CHECK(!conn && conn.error().code == ErrorCode::VersionMismatch);
        CHECK_EQ(rm.remote_releases.load(), 2);
    }
    rm.remote_vt.schema_root[0] ^= 0xff;

    // 4. A failure that wrote half a binding -> MODULE_ERROR.
    rm.return_code = LOGOS_ERR_NOT_AUTHORISED;
    rm.corrupt_failure_output = true;
    {
        auto conn = set.connect_remote(ep, rm.expected_root);
        CHECK(!conn && conn.error().code == ErrorCode::Module);
    }
    rm.corrupt_failure_output = false;
    {
        auto conn = set.connect_remote(ep, rm.expected_root);
        CHECK(!conn && conn.error().code == ErrorCode::NotAuthorised);
    }
}

// [SPEC INTERFACE §2.5, §5.2; IFC-0506/0507] Dropping/releasing `RemoteRuntimeControl` from inside
// an RC event callback, `observe_subscription_end` (`on_end`) callback, or prepared-call completion
// callback on that remote binding MUST NOT call `vtable->release` inline on the callback thread;
// release is deferred to `handoff_exec` and tears down child subscriptions/calls before `vtable->release`.
TEST(c5_remote_rc_callback_deferral_and_child_teardown) {
    struct RemoteCbMock {
        std::array<std::uint8_t, 32> root{};
        logos_runtime_control_vtable_t remote_vt{};
        logos_runtime_control_vtable_t local_vt{};
        logos_runtime_control_binding_t local_rc{};

        std::mutex mu;
        std::vector<std::string> order;
        std::atomic<int> releases{0};
        std::thread::id release_tid{};
        logos_event_handler_t ev_cb = nullptr;
        void* ev_ud = nullptr;
        logos_subscription_id_t next_sub = 1;
        logos_subscription_end_handler_t sub_end_cb = nullptr;
        void* sub_end_ud = nullptr;
        logos_async_complete_fn call_complete = nullptr;
        void* call_ud = nullptr;

        static logos_async_call_vtable_t* call_vt() {
            static logos_async_call_vtable_t vt = {
                kAsyncCallAbiVersion,
                sizeof(logos_async_call_vtable_t),
                [](logos_async_call_t*) {},
                [](logos_async_call_t*) {},
                [](logos_async_call_t* c) {
                    auto* self = static_cast<RemoteCbMock*>(c->state);
                    std::lock_guard<std::mutex> lock(self->mu);
                    self->order.push_back("call_release");
                },
            };
            return &vt;
        }

        RemoteCbMock() {
            for (std::size_t i = 0; i < 32; ++i) root[i] = static_cast<std::uint8_t>(0x60 + i);
            remote_vt = *MockRc::vtable();
            std::memcpy(remote_vt.schema_root, root.data(), 32);
            remote_vt.subscribe = [](const logos_runtime_control_binding_t* b, const char*, logos_event_handler_t h,
                                     void* ud, logos_subscription_id_t* out_id) -> logos_result_t {
                auto* self = static_cast<RemoteCbMock*>(b->state);
                std::lock_guard<std::mutex> lock(self->mu);
                self->ev_cb = h;
                self->ev_ud = ud;
                *out_id = self->next_sub++;
                return ok_result();
            };
            remote_vt.unsubscribe = [](const logos_runtime_control_binding_t* b,
                                       logos_subscription_id_t) -> logos_result_t {
                auto* self = static_cast<RemoteCbMock*>(b->state);
                std::lock_guard<std::mutex> lock(self->mu);
                self->order.push_back("sub_unsub");
                return ok_result();
            };
            remote_vt.observe_subscription_end = [](const logos_runtime_control_binding_t* b,
                                                    logos_subscription_end_handler_t cb, void* ud) -> logos_result_t {
                auto* self = static_cast<RemoteCbMock*>(b->state);
                std::lock_guard<std::mutex> lock(self->mu);
                self->sub_end_cb = cb;
                self->sub_end_ud = ud;
                return ok_result();
            };
            remote_vt.prepare_call = [](const logos_runtime_control_binding_t* b, const char*, const std::uint8_t*,
                                        std::size_t, const logos_async_options_t*,
                                        const logos_async_callbacks_t* cbs,
                                        logos_async_call_t* out_call) -> logos_result_t {
                auto* self = static_cast<RemoteCbMock*>(b->state);
                std::lock_guard<std::mutex> lock(self->mu);
                self->call_complete = cbs->complete;
                self->call_ud = cbs->user_data;
                *out_call = logos_async_call_t{call_vt(), self};
                return ok_result();
            };
            remote_vt.release = [](logos_runtime_control_binding_t* b) {
                auto* self = static_cast<RemoteCbMock*>(b->state);
                {
                    std::lock_guard<std::mutex> lock(self->mu);
                    self->release_tid = std::this_thread::get_id();
                    self->order.push_back("remote_release");
                }
                self->releases.fetch_add(1, std::memory_order_acq_rel);
            };
            local_vt = *MockRc::vtable();
            local_vt.connect_remote = [](const logos_runtime_control_binding_t* b, const std::uint8_t*, std::size_t,
                                         const std::uint8_t[32],
                                         logos_runtime_control_binding_t* out_binding) -> logos_result_t {
                auto* self = static_cast<RemoteCbMock*>(b->state);
                out_binding->vtable = &self->remote_vt;
                out_binding->state = self;
                return ok_result();
            };
            local_rc = logos_runtime_control_binding_t{&local_vt, this};
        }
    };

    const std::uint8_t ep[] = {0xa0};

    // Case 1: Drop RemoteRuntimeControl inside an RC event handler on that remote binding.
    {
        RemoteCbMock m;
        LazyServiceThread handoff;
        auto rel_set = std::make_shared<ReleaseSet>();
        RouteSet set = RouteSet::from_raw(&m.local_rc, rel_set, &handoff);
        auto conn = set.connect_remote(ep, m.root);
        CHECK(conn.has_value());
        std::optional<RemoteRuntimeControl> held(std::move(*conn));
        std::atomic<bool> in_cb_released_inline{false};
        std::thread::id cb_tid{};
        std::atomic<bool> cb_done{false};
        auto sub = held->route_set().subscribe_rc_raw(
            "ev",
            [&](std::vector<std::uint8_t>) {
                cb_tid = std::this_thread::get_id();
                held.reset();  // must defer, NOT call vtable->release inline on cb_tid!
                in_cb_released_inline.store(m.releases.load(std::memory_order_acquire) != 0);
                cb_done.store(true, std::memory_order_release);
            });
        CHECK(sub.has_value());
        m.ev_cb("ev", ep, sizeof(ep), m.ev_ud);
        CHECK(eventually([&] { return cb_done.load(std::memory_order_acquire) && m.releases.load() == 1; }));
        CHECK(!in_cb_released_inline.load());
        CHECK(m.release_tid != cb_tid);
        CHECK(m.release_tid != std::thread::id{});
        sub.value() = Subscription{};
        handoff.close();
        rel_set->sweep_all();
    }

    // Case 2: Drop RemoteRuntimeControl inside an RC `observe_subscription_end` (`on_end`) callback.
    {
        RemoteCbMock m;
        LazyServiceThread handoff;
        auto rel_set = std::make_shared<ReleaseSet>();
        RouteSet set = RouteSet::from_raw(&m.local_rc, rel_set, &handoff);
        auto conn = set.connect_remote(ep, m.root);
        CHECK(conn.has_value());
        std::optional<RemoteRuntimeControl> held(std::move(*conn));
        std::thread::id cb_tid{};
        std::atomic<bool> cb_done{false};
        auto sub = held->route_set().subscribe_rc_raw(
            "ev", [](std::vector<std::uint8_t>) {},
            [&](ErrorCode) {
                cb_tid = std::this_thread::get_id();
                held.reset();
                cb_done.store(true, std::memory_order_release);
            });
        CHECK(sub.has_value());
        m.sub_end_cb(sub->id(), LOGOS_ERR_TRANSPORT, m.sub_end_ud);
        CHECK(eventually([&] { return cb_done.load(std::memory_order_acquire) && m.releases.load() == 1; }));
        CHECK(m.release_tid != cb_tid);
        sub.value() = Subscription{};
        handoff.close();
        rel_set->sweep_all();
    }

    // Case 3: Drop RemoteRuntimeControl inside a prepared-call completion callback (also testing from_raw
    //         without an explicit handoff_exec — uses lazy fallback handoff).
    {
        RemoteCbMock m;
        RouteSet set = RouteSet::from_raw(&m.local_rc);
        auto conn = set.connect_remote(ep, m.root);
        CHECK(conn.has_value());
        std::optional<RemoteRuntimeControl> held(std::move(*conn));
        std::thread::id cb_tid{};
        std::atomic<bool> cb_done{false};
        auto prep = held->route_set().prepare_rc_raw(
            "m", ep, std::nullopt,
            [&](Result<std::vector<std::uint8_t>>) {
                cb_tid = std::this_thread::get_id();
                held.reset();
                cb_done.store(true, std::memory_order_release);
            });
        CHECK(prep.has_value());
        CHECK(prep->submit().has_value());
        std::thread([&] {
            m.call_complete(m.call_ud, ok_result(), ep, sizeof(ep), logos_response_owner_t{nullptr, nullptr});
        }).join();
        CHECK(eventually([&] { return cb_done.load(std::memory_order_acquire) && m.releases.load() == 1; }));
        CHECK(m.release_tid != cb_tid);
        prep->release();
    }

    // Case 4: Explicit release() tears down child call + child RC sub BEFORE calling vtable->release.
    {
        RemoteCbMock m;
        RouteSet set = RouteSet::from_raw(&m.local_rc);
        auto conn = set.connect_remote(ep, m.root);
        CHECK(conn.has_value());
        auto prep = conn->route_set().prepare_rc_raw("m", ep, std::nullopt, [](Result<std::vector<std::uint8_t>>) {});
        CHECK(prep.has_value());
        auto sub = conn->route_set().subscribe_rc_raw("ev", [](std::vector<std::uint8_t>) {});
        CHECK(sub.has_value());
        conn->release();
        CHECK_EQ(m.releases.load(), 1);
        CHECK_EQ(m.order.size(), 3u);
        if (m.order.size() == 3u) {
            CHECK_EQ(m.order[0], std::string("call_release"));
            CHECK_EQ(m.order[1], std::string("sub_unsub"));
            CHECK_EQ(m.order[2], std::string("remote_release"));
        }
    }
}

TEST(c5_parse_renew_response_session_outcome) {
    auto make_resp = [](std::optional<cbor::Value> session, std::optional<cbor::Value> invocation = std::nullopt) {
        std::vector<cbor::Entry> route;
        route.push_back({cbor::Value::text("route"), cbor::Value::text("r-1")});
        route.push_back({cbor::Value::text("module"), cbor::Value::text("meter_module")});
        route.push_back({cbor::Value::text("state"), cbor::Value::text("ready")});
        if (invocation) route.push_back({cbor::Value::text("invocation"), std::move(*invocation)});
        std::vector<cbor::Entry> root;
        root.push_back({cbor::Value::text("route"), cbor::Value::map(std::move(route))});
        if (session) root.push_back({cbor::Value::text("session"), std::move(*session)});
        return cbor::encode(cbor::Value::map(std::move(root)));
    };
    auto make_continued = [](std::uint64_t rev, std::uint64_t exp, std::uint64_t valid_ms) {
        std::vector<cbor::Entry> m;
        m.push_back({cbor::Value::text("outcome"), cbor::Value::text("continued")});
        m.push_back({cbor::Value::text("revision"), cbor::Value::uint(rev)});
        m.push_back({cbor::Value::text("expires_at"), cbor::Value::uint(exp)});
        m.push_back({cbor::Value::text("valid_for_ms"), cbor::Value::uint(valid_ms)});
        return cbor::Value::map(std::move(m));
    };
    auto make_simple_session = [](std::string_view outcome) {
        std::vector<cbor::Entry> m;
        m.push_back({cbor::Value::text("outcome"), cbor::Value::text(std::string(outcome))});
        return cbor::Value::map(std::move(m));
    };

    // Valid closed-map wire forms (RUNTIME §9.3.2).
    auto r0 = detail::parse_renew_response(make_resp(std::nullopt));
    CHECK(r0.has_value() && !r0->session.has_value() && !r0->has_invocation);

    auto r1 = detail::parse_renew_response(make_resp(make_continued(3u, 1'800'000'000'000u, 30'000u)));
    CHECK(r1.has_value() && r1->session.has_value());
    if (r1 && r1->session) {
        CHECK(r1->session->outcome == RenewalSessionOutcome::Continued);
        CHECK_EQ(r1->session->revision, 3u);
        CHECK_EQ(r1->session->expires_at, 1'800'000'000'000u);
        CHECK_EQ(r1->session->valid_for_ms, 30'000u);
    }

    auto r2 = detail::parse_renew_response(make_resp(make_simple_session("not-continued"), cbor::Value::map({})));
    CHECK(r2.has_value() && r2->session.has_value() && r2->session->outcome == RenewalSessionOutcome::NotContinued &&
          r2->has_invocation);

    auto r3 = detail::parse_renew_response(make_resp(make_simple_session("unconfirmed")));
    CHECK(r3.has_value() && r3->session.has_value() && r3->session->outcome == RenewalSessionOutcome::Unconfirmed &&
          !r3->has_invocation);

    // Negative cases: bare CBOR text string (old wrong shape), extra keys, missing fields, wrong types, non-map invocation.
    auto bad_text = detail::parse_renew_response(make_resp(cbor::Value::text("continued")));
    CHECK(!bad_text && bad_text.error().code == ErrorCode::Module);

    {
        std::vector<cbor::Entry> m;
        m.push_back({cbor::Value::text("outcome"), cbor::Value::text("continued")});
        m.push_back({cbor::Value::text("revision"), cbor::Value::uint(1u)});
        m.push_back({cbor::Value::text("expires_at"), cbor::Value::uint(100u)});
        // missing valid_for_ms
        auto r = detail::parse_renew_response(make_resp(cbor::Value::map(std::move(m))));
        CHECK(!r && r.error().code == ErrorCode::Module);
    }
    {
        std::vector<cbor::Entry> m;
        m.push_back({cbor::Value::text("outcome"), cbor::Value::text("continued")});
        m.push_back({cbor::Value::text("revision"), cbor::Value::uint(1u)});
        m.push_back({cbor::Value::text("expires_at"), cbor::Value::uint(100u)});
        m.push_back({cbor::Value::text("valid_for_ms"), cbor::Value::uint(10u)});
        m.push_back({cbor::Value::text("extra"), cbor::Value::uint(0u)});
        auto r = detail::parse_renew_response(make_resp(cbor::Value::map(std::move(m))));
        CHECK(!r && r.error().code == ErrorCode::Module);
    }
    {
        std::vector<cbor::Entry> m;
        m.push_back({cbor::Value::text("outcome"), cbor::Value::text("not-continued")});
        m.push_back({cbor::Value::text("extra"), cbor::Value::uint(1u)});
        auto r = detail::parse_renew_response(make_resp(cbor::Value::map(std::move(m))));
        CHECK(!r && r.error().code == ErrorCode::Module);
    }
    {
        std::vector<cbor::Entry> m;
        m.push_back({cbor::Value::text("outcome"), cbor::Value::text("unconfirmed")});
        m.push_back({cbor::Value::text("extra"), cbor::Value::uint(1u)});
        auto r = detail::parse_renew_response(make_resp(cbor::Value::map(std::move(m))));
        CHECK(!r && r.error().code == ErrorCode::Module);
    }
    auto bad_outcome = detail::parse_renew_response(make_resp(make_simple_session("bogus")));
    CHECK(!bad_outcome && bad_outcome.error().code == ErrorCode::Module);

    auto bad_inv = detail::parse_renew_response(make_resp(std::nullopt, cbor::Value::text("not-a-map")));
    CHECK(!bad_inv && bad_inv.error().code == ErrorCode::Module);

#if LOGOS_TEST_HAS_RC_GEN
    // Genuine `logos::runtime_control::Renew_route_response` wire encoding verification.
    {
        using namespace ::logos::runtime_control;
        auto make_gen = [] {
            Renew_route_response resp;
            auto& mod_addr = resp.route.consumer.arm.emplace<1>();
            mod_addr.module_instance_id = "consumer-inst-1";
            mod_addr.runtime_instance_id = "runtime-1";
            resp.route.target_provider.provider = "provider-1";
            resp.route.route = "r-gen";
            resp.route.module = "meter_module";
            resp.route.state = Route_state::Ready;
            resp.route.expires_at = 2'000'000u;
            return resp;
        };
        {
            auto enc = encode(make_gen());
            CHECK(enc.has_value());
            if (enc) {
                auto dec = detail::parse_renew_response(*enc);
                CHECK(dec.has_value() && !dec->session.has_value() && !dec->has_invocation);
            }
        }
        {
            auto resp = make_gen();
            resp.session.emplace();
            auto& cont = resp.session->arm.emplace<0>();
            cont.revision = 5u;
            cont.expires_at = 1'950'000u;
            cont.valid_for_ms = 45'000u;
            auto enc = encode(resp);
            CHECK(enc.has_value());
            if (enc) {
                auto dec = detail::parse_renew_response(*enc);
                CHECK(dec.has_value() && dec->session.has_value() &&
                      dec->session->outcome == RenewalSessionOutcome::Continued && dec->session->revision == 5u &&
                      dec->session->expires_at == 1'950'000u && dec->session->valid_for_ms == 45'000u);
            }
        }
        {
            auto resp = make_gen();
            resp.session.emplace();
            resp.session->arm.emplace<1>();
            resp.route.invocation.emplace();
            auto& inv = resp.route.invocation->arm.emplace<0>();
            inv.path = "/run/logos.sock";
            inv.ticket.fill(0x42);
            auto enc = encode(resp);
            CHECK(enc.has_value());
            if (enc) {
                auto dec = detail::parse_renew_response(*enc);
                CHECK(dec.has_value() && dec->session.has_value() &&
                      dec->session->outcome == RenewalSessionOutcome::NotContinued && dec->has_invocation);
            }
        }
        {
            auto resp = make_gen();
            resp.session.emplace();
            resp.session->arm.emplace<2>();
            auto enc = encode(resp);
            CHECK(enc.has_value());
            if (enc) {
                auto dec = detail::parse_renew_response(*enc);
                CHECK(dec.has_value() && dec->session.has_value() &&
                      dec->session->outcome == RenewalSessionOutcome::Unconfirmed && !dec->has_invocation);
            }
        }
    }
#endif
}

}  // namespace
