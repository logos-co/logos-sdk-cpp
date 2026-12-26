// tests/test_c5_lease_background.cpp: what a route lease does without holding the caller's thread (`RouteLease`;
// logos-sdk-common docs/ROUTE-LEASE.md R8, R12), over the mocks of `lease_mock.hpp`. Proves:
// - on a confined module's thread the renewal, the open and `close_route` run as prepared calls, and a new handle is made
//   on a thread of the lease's own; no handle with less than the deadline left; `route_async` and `renew_now_async`
//   answer on the module thread;
// - a close, of the lease or its route set, returns at once and leaves no route, handle, thread or waiting use behind,
//   whatever is on its way;
// - the module's callbacks run in their order, on the thread they belong to, may close the lease and the route set, and
//   never run for a module that is gone. The set's close waits for one that runs on another thread.
#include "lease_mock.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace lease_mock;

// --- R8: a confined module's thread -------------------------------------------------------------------

TEST(lease_on_a_confined_thread_renews_in_the_background) {
    Confined c;
    std::atomic<int> hooks{0};
    std::atomic<int> hooks_off_thread{0};
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    o.on_replaced = [&](const LeaseReplacement&) {
        hooks.fetch_add(1);
        if (!c.is_module_thread()) hooks_off_thread.fetch_add(1);
    };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    // The first open, from a thread that may block.
    auto h1 = lease->route();
    CHECK(h1.has_value());
    c.now = kT0 + kValidity - 2000;  // due, with 2 s left
    std::optional<Result<Route>> plain, tight;
    std::atomic<int> answered{0};
    Result<Route> waited = unexpected(Failure(ErrorCode::Module));
    std::atomic<bool> answered_on_thread{false};
    c.on_module_thread([&] {
        plain = lease->route(1000);   // fits: the current handle, the renewal started
        tight = lease->route(3000);   // does not: NOT_READY, nothing dispatched
        lease->route_async(3000, [&](Result<Route> r) {
            waited = std::move(r);
            answered_on_thread = c.is_module_thread();
            answered.fetch_add(1);
        });
    });
    CHECK(plain.has_value() && plain->has_value() && (*plain)->route_id() == h1->route_id());
    CHECK(tight.has_value() && !tight->has_value() && tight->error().code == ErrorCode::NotReady);
    CHECK_EQ(answered.load(), 0);
    CHECK_EQ(c.rc.prepared_count(), 1u);  // one renewal for all three
    CHECK_EQ(c.rc.renews.load(), 0);
    std::thread([&] { c.rc.complete(0); }).join();  // the answer, on a thread of the Runtime's
    CHECK(eventually([&] { return answered.load() == 1; }));
    CHECK(waited.has_value() && waited->route_id() == h1->route_id());  // renewed, and so kept
    CHECK(answered_on_thread.load());
    CHECK_EQ(hooks.load(), 0);
    CHECK_EQ(c.rc.renews.load(), 1);
    // A route that ended: the open runs in the background too; a renewal refused with NOT_AUTHORISED opens one.
    c.now = kT0 + 3 * kValidity;
    std::optional<Result<Route>> during;
    c.on_module_thread([&] { during = lease->route(); });
    CHECK(during.has_value() && !during->has_value() && during->error().code == ErrorCode::NotReady);
    CHECK_EQ(c.rc.prepared_count(), 2u);
    std::thread([&] { c.rc.complete(1); }).join();  // renew_route: NOT_AUTHORISED
    CHECK(eventually([&] { return c.rc.prepared_count() == 3u; }));
    std::thread([&] { c.rc.complete(2); }).join();  // establish_route
    CHECK(eventually([&] { return hooks.load() == 1; }));
    CHECK_EQ(hooks_off_thread.load(), 0);
    CHECK_EQ(c.rc.establishes.load(), 2);
    std::optional<Result<Route>> after;
    c.on_module_thread([&] { after = lease->route(); });
    CHECK(after.has_value() && after->has_value());
    CHECK_EQ(lease->runtime_route_id(), std::string("route-2"));
    // [ROUTE-LEASE R11] On the module thread the route is closed by name too, with a prepared call.
    c.on_module_thread([&] { lease->close(); });
    CHECK_EQ(c.rc.closes.load(), 0);
    CHECK_EQ(c.rc.prepared_count(), 4u);
    CHECK_EQ(c.rc.prepared_method(3), std::string("close_route"));
}

// [ROUTE-LEASE R4, R8] The same in the background: after a TRANSPORT_ERROR end a renewal, which keeps the route; after a
// NOT_READY end a renewal refused with NOT_READY, then the open.
TEST(lease_on_a_confined_thread_renews_after_a_handle_end) {
    Confined c;
    std::atomic<int> hooks{0};
    std::atomic<int> reopens{0};
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    o.on_replaced = [&](const LeaseReplacement& r) {
        hooks.fetch_add(1);
        if (r.reopened) reopens.fetch_add(1);
    };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    CHECK(lease->route().has_value());  // the first open, from a thread that may block
    c.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
    std::optional<Result<Route>> during;
    c.on_module_thread([&] { during = lease->route(); });
    CHECK(during.has_value() && !during->has_value() && during->error().code == ErrorCode::NotReady);
    CHECK_EQ(c.rc.prepared_count(), 1u);
    std::thread([&] { c.rc.complete(0); }).join();  // renew_route: OK
    CHECK(eventually([&] { return hooks.load() == 1; }));
    CHECK_EQ(reopens.load(), 0);
    CHECK_EQ(c.rc.establishes.load(), 1);
    CHECK_EQ(lease->runtime_route_id(), std::string("route-1"));
    // Closed outside the lease.
    c.rc.close("route-1");
    c.rc.handle(1).end(LOGOS_ERR_NOT_READY);
    c.on_module_thread([&] { during = lease->route(); });
    CHECK(during.has_value() && !during->has_value() && during->error().code == ErrorCode::NotReady);
    CHECK_EQ(c.rc.prepared_count(), 2u);
    std::thread([&] { c.rc.complete(1); }).join();  // renew_route: NOT_READY
    CHECK(eventually([&] { return c.rc.prepared_count() == 3u; }));
    std::thread([&] { c.rc.complete(2); }).join();  // establish_route
    CHECK(eventually([&] { return hooks.load() == 2; }));
    CHECK_EQ(reopens.load(), 1);
    CHECK_EQ(c.rc.renews.load(), 2);
    CHECK_EQ(lease->runtime_route_id(), std::string("route-2"));
    c.on_module_thread([&] { lease->close(); });
}

// [ROUTE-LEASE R8] One lease used from its module's thread and from another: a callback that waits for a renewal that
// blocks on the other thread is answered when it ends, on the module's thread.
TEST(lease_answers_a_waiting_callback_after_a_blocking_renewal) {
    Confined c;
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    CHECK(lease->route().has_value());  // the first open, from a thread that may block
    c.now = kT0 + kValidity - 2000;     // due, with 2 s left
    std::atomic<bool> in_renewal{false};
    std::atomic<bool> go{false};
    c.rc.before_blocking = [&](std::string_view m) {
        if (m != "renew_route") return;
        in_renewal = true;
        (void)eventually([&] { return go.load(); });
    };
    std::optional<Result<Route>> renewed;
    std::thread other([&] { renewed = lease->route(); });
    CHECK(eventually([&] { return in_renewal.load(); }));
    std::atomic<int> answered{0};
    std::atomic<bool> on_thread{false};
    Result<Route> got = unexpected(Failure(ErrorCode::Module));
    c.on_module_thread([&] {
        lease->route_async(3000, [&](Result<Route> r) {
            got = std::move(r);
            on_thread = c.is_module_thread();
            answered.fetch_add(1);
        });
    });
    CHECK_EQ(answered.load(), 0);         // the current handle does not have 3 s left: it waits
    CHECK_EQ(c.rc.prepared_count(), 0u);  // for the running renewal, not a second one
    go = true;
    other.join();
    CHECK(renewed.has_value() && renewed->has_value());
    CHECK(eventually([&] { return answered.load() == 1; }));
    CHECK(got.has_value() && renewed.has_value() && renewed->has_value() &&
          got->route_id() == (*renewed)->route_id());
    CHECK(on_thread.load());
    CHECK_EQ(c.rc.renews.load(), 1);
    c.on_module_thread([&] { lease->close(); });
}

// A thread that waits for a lease's background renewal returns when the route set closes: the close releases the
// renewal's prepared call, whose completion then never comes.
TEST(lease_wait_ends_when_its_route_set_closes) {
    Confined c;
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    CHECK(lease->route().has_value());
    c.now = kT0 + kValidity - 2000;
    std::optional<Result<Route>> started;
    c.on_module_thread([&] { started = lease->route(3000); });  // the renewal, in the background
    CHECK(started.has_value() && !started->has_value());
    CHECK_EQ(c.rc.prepared_count(), 1u);  // never completed
    std::atomic<bool> done{false};
    std::optional<Result<Route>> waited;
    std::thread other([&] {
        waited = lease->route();  // due: waits for the running renewal
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!done.load());
    c.routes->close();
    const bool returned = eventually([&] { return done.load(); });
    CHECK(returned);
    if (!returned) lease->close();  // the way out where the close did not reach the lease
    other.join();
    CHECK(waited.has_value() && !waited->has_value() && waited->error().code == ErrorCode::NotReady);
}

#if LOGOS_SDK_EXCEPTIONS
// [Fable F3] Something that throws between a renewal's start and its end (here the caller's clock, read as the renewal
// ends) leaves no use waiting for it: the next use runs a renewal of its own.
TEST(lease_renewal_that_throws_leaves_no_use_waiting) {
    Fixture f;
    std::atomic<bool> armed{false};
    LeaseOptions o = f.options();
    o.clock = [&]() -> std::uint64_t {
        if (armed.load() && f.rc.renews.load() == 1) {
            armed = false;
            throw std::runtime_error("the clock failed");
        }
        return f.now.load();
    };
    auto l = f.routes.lease(request(), o);
    CHECK(l.has_value());
    CHECK(l->route().has_value());
    f.now = kT0 + kValidity - 1000;  // due
    armed = true;
    bool threw = false;
    try {
        (void)l->route();
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
    CHECK_EQ(f.rc.renews.load(), 1);
    std::atomic<bool> done{false};
    std::optional<Result<Route>> next;
    std::thread other([&] {
        next = l->route();
        done = true;
    });
    const bool returned = eventually([&] { return done.load(); });
    CHECK(returned);
    if (!returned) l->close();  // the way out where the renewal stayed marked as running
    other.join();
    CHECK(next.has_value() && next->has_value());
    CHECK_EQ(f.rc.renews.load(), 2);
}

// The same with a callback waiting on the module's thread: it is answered with a failure there.
TEST(lease_renewal_that_throws_answers_the_waiting_callbacks) {
    Confined c;
    std::atomic<bool> armed{false};
    LeaseOptions o;
    o.clock = [&]() -> std::uint64_t {
        if (armed.load() && c.rc.renews.load() == 1) {
            armed = false;
            throw std::runtime_error("the clock failed");
        }
        return c.now.load();
    };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    CHECK(lease->route().has_value());
    c.now = kT0 + kValidity - 2000;
    std::atomic<bool> in_renewal{false};
    std::atomic<bool> go{false};
    c.rc.before_blocking = [&](std::string_view m) {
        if (m != "renew_route") return;
        in_renewal = true;
        (void)eventually([&] { return go.load(); });
    };
    armed = true;
    std::atomic<bool> threw{false};
    std::thread other([&] {
        try {
            (void)lease->route();
        } catch (const std::runtime_error&) {
            threw = true;
        }
    });
    CHECK(eventually([&] { return in_renewal.load(); }));
    std::atomic<int> answered{0};
    std::atomic<bool> on_thread{false};
    Result<Route> got = Route{};
    c.on_module_thread([&] {
        lease->route_async(3000, [&](Result<Route> r) {
            got = std::move(r);
            on_thread = c.is_module_thread();
            answered.fetch_add(1);
        });
    });
    go = true;
    other.join();
    CHECK(threw.load());
    const bool heard = eventually([&] { return answered.load() == 1; });
    CHECK(heard);
    if (!heard) {  // the renewal stayed marked as running: the next use would wait for ever
        c.on_module_thread([&] { lease->close(); });
        return;
    }
    CHECK(!got.has_value() && got.error().code == ErrorCode::Module);
    CHECK(on_thread.load());
    // And the next use renews.
    c.rc.before_blocking = {};
    CHECK(lease->route().has_value());
    CHECK_EQ(c.rc.renews.load(), 2);
    c.on_module_thread([&] { lease->close(); });
}
#endif

TEST(lease_non_blocking_thread_guard_qt_main_thread) {
    // [S1-C5] On a plain non-SDK thread (simulating Qt's main thread in `logos-qt-host` SharedHooks
    // mode) guarded by `NonBlockingThreadGuard`, blocking calls are refused with `NOT_READY`, and
    // `RouteLease::{route_async, renew_if_due, close}` stay strictly non-blocking.
    Fixture f;
    RouteLease lease = f.lease();
    std::atomic<bool> blocking_called{false};
    f.rc.before_blocking = [&](std::string_view) { blocking_called.store(true); };

    CHECK(!logos::sdk::is_on_module_thread());
    CHECK(!logos::sdk::is_non_blocking_thread());
    {
        logos::sdk::NonBlockingThreadGuard qt_main;
        CHECK(!logos::sdk::is_on_module_thread());
        CHECK(logos::sdk::is_non_blocking_thread());

        // Blocking RC & route open calls fail immediately without reaching the mock.
        const std::uint8_t kEmpty[1] = {0xa0};
        auto rc_res = f.routes.call_rc_raw("list_modules", kEmpty);
        CHECK(!rc_res.has_value() && rc_res.error().code == ErrorCode::NotReady);
        auto open_res = f.routes.open_route(request());
        CHECK(!open_res.has_value() && open_res.error().code == ErrorCode::NotReady);
        CHECK(!blocking_called.load());

        // `RouteLease::route_async` starts a prepared async establish rather than blocking.
        std::atomic<bool> got_route{false};
        Route materialized;
        lease.route_async(std::nullopt, [&](Result<Route> r) {
            if (r) {
                materialized = *r;
                got_route.store(true);
            }
        });
        CHECK(!blocking_called.load());
        CHECK_EQ(f.rc.prepared_count(), 1u);
        std::thread([&] { f.rc.complete(0); }).join();
        CHECK(eventually([&] { return got_route.load(); }));
        CHECK(!blocking_called.load());

        // Blocking `Route::call_raw` on the materialized handle is also refused on this thread.
        auto call_res = materialized.call_raw("m", kEmpty);
        CHECK(!call_res.has_value() && call_res.error().code == ErrorCode::NotReady);

        // `renew_if_due` and `close` also stay strictly non-blocking under `NonBlockingThreadGuard`.
        f.now.store(kT0 + kValidity - 1000);
        CHECK(lease.renew_if_due().has_value());
        CHECK(!blocking_called.load());
        CHECK_EQ(f.rc.prepared_count(), 2u);
        lease.close();
        CHECK(!blocking_called.load());
        CHECK_EQ(f.rc.closes.load(), 0);  // no blocking close_route on this thread, but a prepared one
        CHECK_EQ(f.rc.prepared_method(2), std::string("close_route"));
    }
    CHECK(!logos::sdk::is_non_blocking_thread());
}

// [ROUTE-LEASE R6, R8; G1417] A consumer whose only uses are on such a thread. This SDK does not refuse a subscription
// there, but the binding may take its time: so a try runs where the carrying at a replacement runs, never in the use.
TEST(lease_carry_tries_again_off_a_guarded_thread) {
    for (const bool stays : {false, true}) {
        Fixture f;
        RouteLease lease = f.lease();
        CHECK(lease.route().has_value());
        const NonBlockingThreadGuard ui;
        std::atomic<int> heard{0};
        std::atomic<int> code{0};
        auto sub = ClientRoute(lease).subscribe<Detail>("e", [&](const Detail&) { heard.fetch_add(1); },
                                                        [&](ErrorCode e) { code = static_cast<int>(e); });
        CHECK(sub.has_value());
        CHECK(g_subscribed_on.load() == std::this_thread::get_id());
        const int asked = g_subscribes.load();
        g_subscribe_code = LOGOS_ERR_NOT_READY;
        f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
        CHECK(lease.renew_if_due().has_value());
        std::thread([&] { f.rc.complete(0); }).join();
        CHECK(eventually([&] { return g_subscribes.load() == asked + 1; }));
        CHECK_EQ(f.rc.handle_count(), 2u);
        if (!stays) g_subscribe_code = LOGOS_OK;
        int tries = 1;
        for (int i = 1; i <= 40; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            f.now += 1000;
            CHECK(lease.renew_if_due().has_value());
            CHECK(g_subscribed_on.load() != std::this_thread::get_id());
            if (i == 1 || (stays && (i == 3 || i == 7 || i == 15))) {
                CHECK_EQ(code.load(), 0);
                ++tries;
                CHECK(eventually([&] { return g_subscribes.load() == asked + tries; }));
            }
        }
        g_subscribe_code = LOGOS_OK;
        CHECK_EQ(g_subscribes.load(), asked + tries);
        CHECK_EQ(f.rc.handle(1).subscriptions(), stays ? 0u : 1u);
        f.rc.handle(1).deliver(numbered(1));
        CHECK(eventually([&] { return stays ? code.load() != 0 : heard.load() == 1; }));
        CHECK_EQ(code.load(), stays ? static_cast<int>(ErrorCode::NotReady) : 0);
    }
}

// [ROUTE-LEASE R6; G1417] A try that one use has queued is not made by the next one, when both are on a thread that may
// not block: neither before the other thread has come to it, nor when there is none. A use that may wait makes it.
TEST(lease_carry_leaves_a_queued_try_to_a_thread_that_may_wait) {
    Fixture f;
    Loop loop;
    RouteSet routes = RouteSet::from_raw(&f.rc.binding, f.set, &f.svc, &loop);
    auto lease = routes.lease(request(), f.options());
    CHECK(lease.has_value());
    std::atomic<int> ends{0};
    auto sub = ClientRoute(*lease).subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode) { ends.fetch_add(1); });
    CHECK(sub.has_value());
    const int asked = g_subscribes.load();
    const auto tries = [&] { return g_subscribes.load() - asked; };
    const auto uses = [&](int n) {
        const NonBlockingThreadGuard ui;
        for (int i = 0; i < n; ++i) CHECK(lease->renew_if_due().has_value());
    };
    const auto elsewhere = [&] {
        std::thread::id there;
        std::thread([&] {
            there = std::this_thread::get_id();
            loop.run();
        }).join();
        return g_subscribed_on.load() == there;
    };
    g_subscribe_code = LOGOS_ERR_NOT_READY;
    f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
    CHECK(lease->renew_if_due().has_value());
    CHECK_EQ(tries(), 1);
    // The other thread has not come to it yet.
    f.now += 1000;
    uses(3);
    CHECK_EQ(tries(), 1);
    CHECK_EQ(loop.waiting(), 1u);
    CHECK(elsewhere());
    CHECK_EQ(tries(), 2);
    // There is none, and then there is one again.
    loop.take(false);
    f.now += 2000;
    uses(3);
    CHECK_EQ(tries(), 2);
    loop.take(true);
    uses(3);
    CHECK_EQ(tries(), 2);
    CHECK_EQ(loop.waiting(), 1u);
    CHECK(elsewhere());
    CHECK_EQ(tries(), 3);
    // There is none, and a use that may wait comes.
    loop.take(false);
    f.now += 4000;
    uses(3);
    CHECK_EQ(tries(), 3);
    g_subscribe_code = LOGOS_OK;
    CHECK(lease->renew_if_due().has_value());
    CHECK_EQ(tries(), 4);
    CHECK(g_subscribed_on.load() == std::this_thread::get_id());
    CHECK_EQ(f.rc.handle(1).subscriptions(), 1u);
    CHECK_EQ(ends.load(), 0);
    loop.take(true);
    routes.close();
    loop.run();
}

// The same for a use on such a thread that is telling a replacement when another thread's use queues a try.
TEST(lease_carry_is_not_made_by_a_use_that_tells_a_replacement) {
    Fixture f;
    Loop loop;
    RouteSet routes = RouteSet::from_raw(&f.rc.binding, f.set, &f.svc, &loop);
    std::function<void()> in_hook;
    auto lease = routes.lease(request(), f.options([&](const LeaseReplacement&) {
        if (in_hook) in_hook();
    }));
    CHECK(lease.has_value());
    auto sub = ClientRoute(*lease).subscribe<Detail>("e", [](const Detail&) {});
    CHECK(sub.has_value());
    // A replacement in a handler of a route is told by another thread, or by the next use.
    std::atomic<bool> replaced{false};
    auto h = lease->route();
    CHECK(h.has_value());
    auto own = h->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
        f.rc.replace_handles(true);
        CHECK(lease->renew_now().has_value());
        f.rc.replace_handles(false);
        replaced = true;
    });
    CHECK(own.has_value());
    const int asked = g_subscribes.load();
    g_subscribe_code = LOGOS_ERR_NOT_READY;
    f.rc.handle(0).deliver(numbered(1));
    CHECK(eventually([&] { return replaced.load(); }));
    CHECK_EQ(f.rc.handle_count(), 2u);
    CHECK_EQ(g_subscribes.load() - asked, 0);
    std::thread::id hook_on;
    in_hook = [&] {
        hook_on = std::this_thread::get_id();
        f.now += 1000;
        std::thread([&] { CHECK(lease->renew_if_due().has_value()); }).join();
    };
    {
        const NonBlockingThreadGuard ui;
        CHECK(lease->renew_if_due().has_value());
    }
    CHECK(hook_on == std::this_thread::get_id());
    CHECK_EQ(g_subscribes.load() - asked, 1);
    in_hook = {};
    g_subscribe_code = LOGOS_OK;
    std::thread([&] { loop.run(); }).join();
    CHECK_EQ(g_subscribes.load() - asked, 2);
    CHECK(g_subscribed_on.load() != std::this_thread::get_id());
    CHECK_EQ(f.rc.handle(1).subscriptions(), 1u);
    routes.close();
    loop.run();
}

TEST(lease_confined_renewal_session_bounds_and_unconfirmed) {
    Confined c;
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    CHECK(lease->route().has_value());  // initial open off module thread

    const std::uint64_t t_start = kT0 + kValidity - 2000u;
    c.now = t_start;
    c.rc.renew_cfg = MockRc::RenewConfig{
        .active = true,
        .include_invocation = false,
        .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/1u,
                                  /*expires_at=*/t_start + 50'000u, /*valid_for_ms=*/18'000u},
        .override_route_expires_at = std::optional<std::uint64_t>(t_start + 60'000u),
        .advance_clock_ms = 1'000u,
    };
    std::atomic<int> answered{0};
    Result<Route> got = unexpected(Failure(ErrorCode::Module));
    c.on_module_thread([&] {
        lease->route_async(3000u, [&](Result<Route> r) {
            got = std::move(r);
            answered.fetch_add(1);
        });
    });
    CHECK_EQ(c.rc.prepared_count(), 1u);
    std::thread([&] { c.rc.complete(0); }).join();
    CHECK(eventually([&] { return answered.load() == 1; }));
    CHECK(got.has_value());
    CHECK(lease->expires_at() == t_start + 18'000u);

    // Async `unconfirmed` must NOT advance `expires_at` and answers the waiting callback with NOT_READY [G1400].
    const std::uint64_t t2 = t_start + 17'000u;
    c.now = t2;
    c.rc.renew_cfg = MockRc::RenewConfig{
        .active = true,
        .include_invocation = false,
        .session = RenewalSession{RenewalSessionOutcome::Unconfirmed, 0u, 0u, 0u},
        .override_route_expires_at = std::optional<std::uint64_t>(t2 + 60'000u),
        .advance_clock_ms = 0u,
    };
    Result<Route> got2 = unexpected(Failure(ErrorCode::Module));
    c.on_module_thread([&] {
        lease->route_async(3000u, [&](Result<Route> r) {
            got2 = std::move(r);
            answered.fetch_add(1);
        });
    });
    CHECK_EQ(c.rc.prepared_count(), 2u);
    std::thread([&] { c.rc.complete(1); }).join();
    CHECK(eventually([&] { return answered.load() == 2; }));
    CHECK(!got2 && got2.error().code == ErrorCode::NotReady);
    CHECK(lease->expires_at() == t_start + 18'000u);  // predecessor bound preserved!
    c.on_module_thread([&] { lease->close(); });
}

// --- R8: the handle that is made in the background -----------------------------------------------------

// Holds `materialize_route` until `go`, on whatever thread the lease calls it.
struct HeldMaterialize {
    std::atomic<bool> go{false};
    std::atomic<bool> on_module_thread{false};
    std::thread::id thread;
    explicit HeldMaterialize(Confined& c) {
        c.rc.before_materialize = [this, &c] {
            thread = std::this_thread::get_id();
            on_module_thread = c.is_module_thread();
            (void)eventually([this] { return go.load(); });
        };
    }
};

// A confined lease whose handle has just ended, and whose renewal has been answered: its next handle is being made.
struct Making {
    Confined c;
    std::vector<std::string> told;  // the module thread's alone
    std::atomic<int> tells{0};
    std::optional<RouteLease> lease;
    HeldMaterialize held{c};
    std::thread::id completed_on;
    std::atomic<bool> clock_gone{false};  // its owner has freed what the clock uses
    std::atomic<int> late_readings{0};    // and the lease read it
    std::atomic<bool> hold_clock{false};  // a reading waits meanwhile
    std::atomic<bool> reading{false};

    explicit Making(bool waiter) {
        held.go = true;
        LeaseOptions o;
        o.clock = [this] { return read_clock(); };
        o.on_replaced = [this](const LeaseReplacement&) { tell("hook"); };
        auto l = c.routes->lease(request(), o);
        CHECK(l.has_value() && l->route().has_value());  // the first open, from a thread that may block
        lease = *l;
        held.go = false;
        c.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
        c.on_module_thread([&] {
            if (waiter) {
                lease->route_async(std::nullopt, [this](Result<Route> r) { tell(r ? "handle" : "failure"); });
            } else {
                CHECK(!lease->route().has_value());
            }
        });
        std::thread runtime([&] {
            completed_on = std::this_thread::get_id();
            c.rc.complete(0);  // returns although the handle is not made yet
        });
        runtime.join();
        CHECK(eventually([&] { return c.rc.materializing.load() == 1; }));
    }
    std::uint64_t read_clock() {
        if (clock_gone.load()) late_readings.fetch_add(1);
        while (hold_clock.load()) {
            reading = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return c.now.load();
    }
    void tell(const char* what) {
        told.push_back(c.is_module_thread() ? what : std::string(what) + ", off the module's thread");
        tells.fetch_add(1);
    }
};

// [ROUTE-LEASE R8, R12; G1404] `materialize_route` runs on neither the module's thread nor the Runtime's; the module is
// told on its own thread, the hook before the use that waited.
TEST(lease_makes_a_handle_on_a_thread_of_its_own) {
    Making m(/*waiter=*/true);
    CHECK(!m.held.on_module_thread.load());
    CHECK(m.held.thread != m.completed_on);
    std::optional<Result<Route>> during;
    m.c.on_module_thread([&] { during = m.lease->route(); });  // free meanwhile
    CHECK(during.has_value() && !during->has_value() && during->error().code == ErrorCode::NotReady);
    CHECK_EQ(m.tells.load(), 0);
    m.held.go = true;
    CHECK(eventually([&] { return m.tells.load() == 2; }));
    CHECK((m.told == std::vector<std::string>{"hook", "handle"}));
    m.c.on_module_thread([&] { CHECK(m.lease->route().has_value()); });
}

// A failure to make it is the renewal's failure, and the next use tries again.
TEST(lease_handle_that_cannot_be_made_is_tried_again) {
    Making m(/*waiter=*/true);
    m.c.rc.materialize_code = LOGOS_ERR_TRANSPORT;
    m.held.go = true;
    CHECK(eventually([&] { return m.tells.load() == 1; }));
    CHECK((m.told == std::vector<std::string>{"failure"}));
    m.c.rc.materialize_code = LOGOS_OK;
    m.c.on_module_thread([&] { CHECK(!m.lease->route().has_value()); });
    CHECK_EQ(m.c.rc.prepared_method(1), std::string("renew_route"));
    std::thread([&] { m.c.rc.complete(1); }).join();
    CHECK(eventually([&] { return m.tells.load() == 2; }));
    CHECK_EQ(m.c.rc.establishes.load(), 1);
}

// [ROUTE-LEASE R8, R11] A close meanwhile returns at once. The handle that comes too late is released, the route closed
// by its name once, and nobody is told; `close_async` tells when both are done.
TEST(lease_closed_while_its_handle_is_made) {
    Making m(/*waiter=*/true);
    std::atomic<int> closed{0};
    m.c.on_module_thread([&] { m.lease->close_async([&] { closed.fetch_add(m.c.is_module_thread() ? 1 : 100); }); });
    CHECK_EQ(m.c.rc.materializing.load(), 1);
    CHECK_EQ(m.c.rc.prepared_method(1), std::string("close_route"));
    std::thread([&] { m.c.rc.complete(1); }).join();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(closed.load(), 0);
    m.held.go = true;
    CHECK(eventually([&] { return closed.load() == 1; }));
    CHECK_EQ(m.c.rc.handle_count(), 2u);
    CHECK_EQ(m.c.rc.handle(1).released.load(), 1);
    CHECK_EQ(m.c.rc.closes.load(), 1);
    CHECK_EQ(m.c.rc.prepared_of("close_route"), 1u);
    CHECK_EQ(m.tells.load(), 0);
}

// [ROUTE-LEASE R12] The clocks are the module's, as its callbacks are: it may free what they use after a close, or in its
// own `destroy()`, whatever is on its way.
TEST(lease_that_is_closed_reads_the_clock_no_more) {
    for (const int how : {0, 1, 2}) {
        Making m(/*waiter=*/true);
        if (how == 2) {
            m.c.core->module_gone = true;
        } else {
            m.c.on_module_thread([&] { how == 0 ? m.lease->close() : m.c.routes->close(); });
        }
        m.clock_gone = true;
        m.held.go = true;
        if (how == 2) m.c.core->release_set->sweep_all();
        CHECK(eventually([&] { return m.c.rc.handle_count() == 2u && m.c.rc.handle(1).released.load() == 1; }));
        CHECK_EQ(m.late_readings.load(), 0);
    }
}

// And a close waits for a reading on another thread.
TEST(lease_close_waits_for_a_reading_of_the_clock) {
    for (const bool by_set : {false, true}) {
        Making m(/*waiter=*/false);
        m.held.go = true;
        CHECK(eventually([&] { return m.tells.load() == 1; }));  // the hook: the handle is there
        m.hold_clock = true;
        std::thread use([&] { (void)m.lease->left_ms(); });
        CHECK(eventually([&] { return m.reading.load(); }));
        std::atomic<bool> closed{false};
        std::thread closes([&] {
            by_set ? m.c.routes->close() : m.lease->close();
            closed = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(!closed.load());
        m.hold_clock = false;
        closes.join();
        m.clock_gone = true;
        use.join();
        CHECK_EQ(m.late_readings.load(), 0);
    }
}

// Nobody closed it: the instance's release set waits for the thread that makes the handle.
TEST(lease_helper_thread_ends_with_the_instance) {
    std::atomic<int> materializing{-1};
    {
        Making m(/*waiter=*/false);
        std::thread later([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            m.held.go = true;
        });
        m.c.core->module_gone = true;  // the author's `destroy()` has run
        m.c.core->release_set->sweep_all();
        materializing = m.c.rc.materializing.load();
        CHECK_EQ(m.c.rc.handle(1).released.load(), 1);
        later.join();
        m.c.on_module_thread([] {});
        CHECK_EQ(m.tells.load(), 0);  // [ROUTE-LEASE R12]
    }
    CHECK_EQ(materializing.load(), 0);
}

// [ROUTE-LEASE R8, R11] An open that the Runtime is working on when the lease closes goes on, since its route would stay
// open: the answer names it, and it is closed. Also when the route set closes.
TEST(lease_closed_while_it_opens) {
    for (const bool by_set : {false, true}) {
        Confined c;
        LeaseOptions o;
        o.clock = [&] { return c.now.load(); };
        auto lease = c.routes->lease(request(), o);
        CHECK(lease.has_value());
        std::atomic<int> answered{0};
        c.on_module_thread([&] {
            lease->route_async(std::nullopt, [&](const Result<Route>&) { answered.fetch_add(1); });
            if (by_set) {
                c.routes->close();
            } else {
                lease->close();
            }
        });
        CHECK_EQ(c.rc.prepared_count(), 1u);
        const bool cancelled = c.rc.prepared[0].released.load();
        CHECK(!cancelled);
        if (cancelled) continue;
        std::thread([&] { c.rc.complete(0); }).join();
        CHECK(eventually([&] { return c.rc.prepared_count() == 2u; }));
        CHECK_EQ(c.rc.prepared_method(1), std::string("close_route"));
        CHECK_EQ(text_field(c.rc.prepared[1].params, "route"), std::string("route-1"));
        CHECK_EQ(c.rc.handle_count(), 0u);
        std::thread([&] { c.rc.complete(1); }).join();
        c.on_module_thread([] {});
        CHECK_EQ(answered.load(), 0);
    }
}

// [ROUTE-LEASE R2, R8; G1411] On demand on the module's thread: called back there with the renewal's answer; the plain
// form only begins it, and one that is running answers for the next.
TEST(lease_renews_on_demand_in_the_background) {
    Confined c;
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value() && lease->route().has_value());
    std::vector<int> codes;
    std::atomic<int> answered{0};
    auto on_done = [&](const Result<void>& r) {
        codes.push_back(!c.is_module_thread() ? -1 : r ? 0 : static_cast<int>(r.error().code));
        answered.fetch_add(1);
    };
    c.now = kT0 + 1000;
    c.on_module_thread([&] {
        CHECK(lease->renew_now().has_value());
        lease->renew_now_async(on_done);
        CHECK(lease->route().has_value());  // nothing is due: the handle, meanwhile
    });
    CHECK_EQ(c.rc.prepared_count(), 1u);
    CHECK_EQ(answered.load(), 0);
    std::thread([&] { c.rc.complete(0); }).join();
    CHECK(eventually([&] { return answered.load() == 1; }));
    CHECK(lease->left_ms() == std::optional<std::uint64_t>(kValidity));
    c.rc.renew_code = LOGOS_ERR_NOT_READY;
    c.on_module_thread([&] { lease->renew_now_async(on_done); });
    std::thread([&] { c.rc.complete(1); }).join();
    CHECK(eventually([&] { return answered.load() == 2; }));
    CHECK((codes == std::vector<int>{0, static_cast<int>(ErrorCode::NotReady)}));
}

// [ROUTE-LEASE R8] A renewal that moved nothing: a use whose deadline does not fit is refused at once, whichever form it
// has, and begins none in the pause.
TEST(lease_on_a_confined_thread_refuses_what_no_renewal_can_give) {
    Confined c;
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value() && lease->route().has_value());
    c.rc.renew_cfg.active = true;
    c.rc.renew_cfg.override_route_expires_at = std::optional<std::uint64_t>(kT0 + kValidity);
    c.now = kT0 + kValidity - 4000;
    int waited = 0;
    std::atomic<int> refused{0};
    const auto count = [&](const Result<Route>& r) { refused.fetch_add(!r && r.error().code == ErrorCode::NotReady ? 1 : 100); };
    c.on_module_thread([&] { lease->route_async(30'000, count); });
    std::thread([&] { c.rc.complete(0); }).join();
    CHECK(eventually([&] { return refused.load() == 1; }));  // the renewal gave no more
    c.on_module_thread([&] {
        for (int i = 0; i < 20; ++i) {
            if (!lease->route(30'000).has_value()) ++waited;
            lease->route_async(30'000, count);
            CHECK(lease->route(2'000).has_value());
        }
    });
    CHECK_EQ(waited, 20);
    CHECK_EQ(refused.load(), 21);
    CHECK_EQ(c.rc.prepared_count(), 1u);
}

// --- R12: the module's callbacks ------------------------------------------------------------------------

// Each callback may close the lease, or drop its last copy, whoever caused it; in a confined instance and a shared one.
TEST(lease_callbacks_may_close_the_lease) {
    enum class In { Hook, Waiter, SubscriptionEnd, Handler };
    for (const In in : {In::Hook, In::Waiter, In::SubscriptionEnd, In::Handler}) {
        for (const bool confined : {true, false}) {
            Confined c;
            Fixture f;
            MockRc& rc = confined ? c.rc : f.rc;
            std::atomic<int> ran{0};
            std::optional<RouteLease> lease;
            std::optional<Subscription> sub;
            const auto close = [&] {
                lease->close();
                lease.reset();
                ran.fetch_add(1);
            };
            const auto on_thread = [&](auto&& fn) {
                if (confined) {
                    c.on_module_thread(fn);
                } else {
                    fn();
                }
            };
            LeaseOptions o;
            o.clock = [&] { return confined ? c.now.load() : f.now.load(); };
            o.on_replaced = [&](const LeaseReplacement&) {
                if (in == In::Hook) close();
            };
            auto l = (confined ? *c.routes : f.routes).lease(request(), o);
            CHECK(l.has_value() && l->route().has_value());
            lease = std::move(*l);
            on_thread([&] {
                auto s = ClientRoute(*lease).subscribe<Detail>("e", [&](const Detail&) {
                    if (in == In::Handler) close();
                }, [&](ErrorCode) { close(); });
                CHECK(s.has_value());
                if (s) sub.emplace(std::move(*s));
            });
            if (in == In::SubscriptionEnd) {
                std::thread([&] { rc.handle(0).end_subscriptions(LOGOS_ERR_NOT_AUTHORISED); }).join();
            } else if (in == In::Handler) {
                std::thread([&] { rc.handle(0).deliver(encode_unchecked(Detail{})); }).join();
            } else {
                rc.handle(0).end(LOGOS_ERR_TRANSPORT);
                on_thread([&] {
                    const RouteLease copy = *lease;  // the callback may drop the other one
                    copy.route_async(std::nullopt, [&](const Result<Route>&) {
                        if (in == In::Waiter) close();
                    });
                });
                if (confined) std::thread([&] { rc.complete(0); }).join();
            }
            CHECK(eventually([&] { return ran.load() == 1; }));
            on_thread([&] { sub.reset(); });
            if (confined) {
                CHECK(eventually([&] { return rc.prepared_of("close_route") == 1u; }));
            } else {
                CHECK(eventually([&] { return rc.closes.load() == 1; }));
            }
            on_thread([] {});
            CHECK_EQ(ran.load(), 1);
        }
    }
}

// [ROUTE-LEASE R12] The route set's close returns when no callback of its leases runs on another thread, so whoever
// closes the set may then free what the callback uses. So does the set's destructor, and also when the lease was closed
// before: the lease's own close waits for no hook. And when the end callback has given up its subscription first.
TEST(lease_set_close_waits_for_a_callback) {
    enum class In { Hook, HookOfAClosedLease, SubscriptionEnd, EndThatUnsubscribes };
    for (const In in : {In::Hook, In::HookOfAClosedLease, In::SubscriptionEnd, In::EndThatUnsubscribes}) {
        const bool at_end = in == In::SubscriptionEnd || in == In::EndThatUnsubscribes;
        for (const bool dropped : {false, true}) {
            Fixture f;
            const auto held = std::make_shared<int>(0);
            std::atomic<bool> inside{false};
            std::atomic<bool> go{false};
            std::atomic<bool> closed{false};
            std::atomic<long> holders{0};
            RouteLease lease;
            std::optional<Subscription> sub;
            {
                const auto callback = [held, &inside, &go] {
                    inside = true;
                    (void)eventually([&] { return go.load(); });
                };
                if (at_end) {
                    lease = f.lease();
                    const auto on_end = [callback, in, &sub](ErrorCode) {
                        if (in == In::EndThatUnsubscribes) (void)sub->unsubscribe();
                        callback();
                    };
                    auto s = ClientRoute(lease).subscribe<Detail>("e", [](const Detail&) {}, on_end);
                    CHECK(s.has_value());
                    if (s) sub.emplace(std::move(*s));
                } else {
                    auto l = f.routes.lease(request(), f.options([callback](const LeaseReplacement&) { callback(); }));
                    CHECK(l.has_value() && l->route().has_value());
                    lease = std::move(*l);
                }
            }
            std::thread runs([&] {
                if (at_end) {
                    f.rc.handle(0).end_subscriptions(LOGOS_ERR_NOT_AUTHORISED);
                } else {
                    f.rc.replace_handles(true);
                    (void)lease.renew_now();
                }
            });
            CHECK(eventually([&] { return inside.load(); }));
            if (in == In::HookOfAClosedLease) {
                lease.close();
                CHECK(!go.load());
            }
            std::thread closes([&] {
                if (dropped) {
                    const RouteSet gone = std::move(f.routes);
                } else {
                    f.routes.close();
                }
                holders = held.use_count();
                closed = true;
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            CHECK(!closed.load());
            go = true;
            closes.join();
            runs.join();
            CHECK_EQ(holders.load(), 1);  // this test's own: the callback's went before the close returned
        }
    }
}

// [ROUTE-LEASE R12] The hook may close the set, and then returns at once, also while another thread closes it, whose
// close waits for that hook.
TEST(lease_hook_may_close_the_set_beside_another_close) {
    for (const bool confined : {false, true}) {
        for (const bool beside : {false, true}) {
            Fixture f;
            Confined c;
            RouteSet& routes = confined ? *c.routes : f.routes;
            MockRc& rc = confined ? c.rc : f.rc;
            RouteLease lease;
            std::atomic<bool> inside{false};
            std::atomic<bool> returned{false};
            std::atomic<bool> other{!beside};
            LeaseOptions o = f.options([&](const LeaseReplacement&) {
                inside = true;
                if (beside) CHECK(eventually([&] { return !lease.left_ms().has_value(); }));  // the other one has begun
                routes.close();
                returned = true;
            });
            auto l = routes.lease(request(), std::move(o));
            CHECK(l.has_value() && l->route().has_value());
            lease = std::move(*l);
            rc.replace_handles(true);
            std::thread runs([&] { (void)lease.renew_now(); });
            CHECK(eventually([&] { return inside.load(); }));
            std::thread closes([&] {
                if (beside) routes.close();
                other = true;
            });
            if (!eventually([&] { return returned.load() && other.load(); })) {
                CHECK(!"the two closes wait for each other");
                std::fflush(nullptr);
                std::_Exit(1);  // neither thread can be joined
            }
            runs.join();
            closes.join();
            if (confined) c.on_module_thread([] {});
            CHECK(eventually([&] { return rc.closes.load() + static_cast<int>(rc.prepared_of("close_route")) == 1; }));
            CHECK(!lease.route().has_value());
        }
    }
}

// Off a confined thread, a use inside a route's handler finds a replacement: the hook does not run in that handler, on
// whose thread it may not even unsubscribe [SPEC INTERFACE l.1937-1940], but on the service thread.
TEST(lease_hook_does_not_run_inside_a_handler) {
    Fixture f;
    std::atomic<bool> in_handler{false};
    std::atomic<int> hooks{0};
    std::atomic<int> nested{0};
    std::thread::id handler_thread, hook_thread;
    auto l = f.routes.lease(request(), f.options([&](const LeaseReplacement&) {
        hook_thread = std::this_thread::get_id();
        if (hook_thread == handler_thread && in_handler.load()) nested.fetch_add(1);
        hooks.fetch_add(1);
    }));
    CHECK(l.has_value());
    auto h = l->route();
    CHECK(h.has_value());
    auto sub = h->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
        handler_thread = std::this_thread::get_id();
        in_handler = true;
        CHECK(l->renew_now().has_value());
        in_handler = false;
    });
    CHECK(sub.has_value());
    f.rc.replace_handles(true);
    f.rc.handle(0).deliver({0xa0});
    CHECK(eventually([&] { return hooks.load() == 1; }));
    CHECK_EQ(nested.load(), 0);
    CHECK(hook_thread != handler_thread);
}

// What the callbacks captured goes on the thread that closes, with the close, although a renewal is on its way.
TEST(lease_close_drops_the_callbacks_on_its_own_thread) {
    struct Token {
        std::thread::id* gone;
        explicit Token(std::thread::id* g) : gone(g) {}
        Token(const Token&) = delete;
        Token& operator=(const Token&) = delete;
        ~Token() { *gone = std::this_thread::get_id(); }
    };
    Confined c;
    std::array<std::thread::id, 3> gone{};
    std::thread::id module_thread;
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    {
        auto hook = std::make_shared<Token>(&gone[0]);
        auto end = std::make_shared<Token>(&gone[1]);
        o.on_replaced = [hook = std::move(hook)](const LeaseReplacement&) {};
        o.on_end = [end = std::move(end)](ErrorCode) {};
    }
    auto lease = c.routes->lease(request(), std::move(o));
    o = LeaseOptions{};
    CHECK(lease.has_value() && lease->route().has_value());
    c.now = kT0 + kValidity - 1000;
    c.on_module_thread([&] {
        module_thread = std::this_thread::get_id();
        lease->route_async(5000, [t = std::make_shared<Token>(&gone[2])](const Result<Route>&) { (void)t; });
        CHECK(gone[2] == std::thread::id{});
        lease->close();
        for (const auto& id : gone) CHECK(id == module_thread);
    });
}

// [ROUTE-LEASE R12] No callback begins on an instance that failed, or whose `destroy()` has returned; a use that waits
// for a renewal which such an instance drops returns.
TEST(lease_calls_no_module_that_is_gone) {
    for (const bool failed : {true, false}) {
        Confined c;
        std::atomic<int> called{0};
        LeaseOptions o;
        o.clock = [&] { return c.now.load(); };
        o.on_replaced = [&](const LeaseReplacement&) { called.fetch_add(1); };
        auto lease = c.routes->lease(request(), o);
        CHECK(lease.has_value() && lease->route().has_value());
        c.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
        c.on_module_thread([&] {
            lease->route_async(std::nullopt, [&](const Result<Route>&) { called.fetch_add(1); });
        });
        std::atomic<bool> returned{false};
        std::thread waits([&] {
            (void)lease->route();
            returned = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (failed) {
            c.core->mark_failed_and_report("a test", /*deferred=*/true);
        } else {
            c.core->module_gone = true;
        }
        std::thread([&] { c.rc.complete(0); }).join();
        CHECK(eventually([&] { return returned.load(); }));
        if (!returned.load()) lease->close();
        waits.join();
        (void)c.core->module_thread->call_sync([] {}, /*system=*/true);
        CHECK_EQ(called.load(), 0);
    }
}

// [ROUTE-LEASE R12; G1415] A plain module's `destroy()` does not wait for a callback that has begun, unless it closes the
// route set. The module's object lives until that callback has returned, either way.
TEST(lease_callback_that_runs_when_its_module_is_destroyed) {
    struct Said {
        std::mutex mu;
        std::vector<std::string> log;
        void note(const char* what) {
            std::lock_guard<std::mutex> lock(mu);
            log.emplace_back(what);
        }
    };
    struct Module {
        Said& said;
        const bool closes;
        RouteSet routes;
        std::atomic<bool> stopping{false};
        Module(Said& s, bool c, RouteSet r) : said(s), closes(c), routes(std::move(r)) {}
        ~Module() { said.note("deleted"); }
        void destroy() {
            stopping = true;
            if (closes) routes.close();
            said.note("destroy");
        }
    };
    for (const bool closes : {true, false}) {
        Said said;
        std::atomic<std::uint64_t> now{kT0};
        MockRc rc;
        rc.clock = &now;
        logos_module_init_input_t in{};
        in.runtime_control = &rc.binding;
        const auto core = std::make_shared<detail::InstanceCore>(in, false);
        auto owned = std::make_unique<Module>(said, closes, RouteSet::create(Services(core.get())));
        Module& m = *owned;
        provider::ProviderContext<Module> module(core, std::move(owned));
        std::atomic<bool> inside{false};
        LeaseOptions o;
        o.clock = [&] { return now.load(); };
        o.on_replaced = [&](const LeaseReplacement&) {
            inside = true;
            CHECK(eventually([&] { return closes ? m.stopping.load() : core->module_gone.load(); }));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            m.said.note("callback");
        };
        auto lease = m.routes.lease(request(), std::move(o));
        CHECK(lease.has_value());
        auto h = lease->route();
        CHECK(h.has_value());
        // In a handler, so that the hook runs on the service thread.
        auto sub = h->subscribe_raw("e", [&](std::vector<std::uint8_t>) { CHECK(lease->renew_now().has_value()); });
        CHECK(sub.has_value());
        rc.replace_handles(true);
        std::thread([&] { rc.handle(0).deliver({0xa0}); }).join();
        CHECK(eventually([&] { return inside.load(); }));
        module.destroy_all();
        const std::vector<std::string> closed{"callback", "destroy", "deleted"};
        const std::vector<std::string> open{"destroy", "callback", "deleted"};
        CHECK(said.log == (closes ? closed : open));
    }
}

// [ROUTE-LEASE R6; G1412] In confined mode, events that wait for the module's thread behind a replacement: the carried
// part delivers them first.
TEST(lease_carry_keeps_the_order_on_a_confined_thread) {
    Confined c;
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value() && lease->route().has_value());
    std::vector<std::uint64_t> heard;
    std::atomic<int> count{0};
    std::optional<Subscription> sub;
    c.on_module_thread([&] {
        auto s = ClientRoute(*lease).subscribe<Detail>("e", [&](const Detail& d) {
            heard.push_back(number_of(d));
            count.fetch_add(1);
        });
        CHECK(s.has_value());
        if (s) sub.emplace(std::move(*s));
        c.rc.replace_handles(true);
        CHECK(lease->renew_now().has_value());
        std::thread([&] { c.rc.complete(0); }).join();
        CHECK(eventually([&] { return c.rc.handle_count() == 2u && !lease->runtime_route_id().empty(); }));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the replacement's task is queued behind this one
        c.rc.handle(0).deliver(numbered(1));
        c.rc.handle(0).deliver(numbered(2));
    });
    CHECK(eventually([&] { return c.rc.handle(1).subscriptions() == 1u; }));
    c.rc.handle(1).deliver(numbered(3));
    CHECK(eventually([&] { return count.load() == 3; }));
    CHECK((heard == std::vector<std::uint64_t>{1, 2, 3}));
    c.on_module_thread([&] { sub.reset(); });
}

// [ROUTE-LEASE R6; G1417] In confined mode a refused resubscription is tried again on the module's thread, at a use
// that comes after its pause, and a refusal that stays is told there.
TEST(lease_carry_tries_again_on_a_confined_thread) {
    for (const bool stays : {false, true}) {
        Confined c;
        LeaseOptions o;
        o.clock = [&] { return c.now.load(); };
        auto lease = c.routes->lease(request(), o);
        CHECK(lease.has_value() && lease->route().has_value());
        std::atomic<int> count{0};
        std::atomic<int> code{0};
        std::atomic<bool> elsewhere{false};
        std::optional<Subscription> sub;
        std::thread::id module_thread;
        c.on_module_thread([&] {
            module_thread = std::this_thread::get_id();
            auto s = ClientRoute(*lease).subscribe<Detail>("e", [&](const Detail&) { count.fetch_add(1); },
                                                           [&](ErrorCode e) {
                                                               elsewhere = std::this_thread::get_id() != module_thread;
                                                               code = static_cast<int>(e);
                                                           });
            CHECK(s.has_value());
            if (s) sub.emplace(std::move(*s));
        });
        const int asked = g_subscribes.load();
        const auto tick = [&] { c.on_module_thread([&] { CHECK(lease->renew_if_due().has_value()); }); };
        g_subscribe_code = LOGOS_ERR_NOT_READY;
        c.rc.handle(0).end(LOGOS_ERR_NOT_READY);
        tick();
        c.rc.complete(0);
        CHECK(eventually([&] { return g_subscribes.load() == asked + 1; }));
        CHECK_EQ(c.rc.handle_count(), 2u);
        if (!stays) g_subscribe_code = LOGOS_OK;
        for (int i = 0; i < 20; ++i) {
            tick();
            c.on_module_thread([] {});  // the task that the tick queued has run
            c.now += 1000;
        }
        g_subscribe_code = LOGOS_OK;
        CHECK_EQ(g_subscribes.load(), asked + (stays ? 5 : 2));
        CHECK_EQ(c.rc.handle(1).subscriptions(), stays ? 0u : 1u);
        c.rc.handle(1).deliver(numbered(1));
        CHECK(eventually([&] { return stays ? code.load() != 0 : count.load() == 1; }));
        CHECK_EQ(code.load(), stays ? static_cast<int>(ErrorCode::NotReady) : 0);
        CHECK(!elsewhere.load());
        c.on_module_thread([&] { sub.reset(); });
    }
}

}  // namespace
