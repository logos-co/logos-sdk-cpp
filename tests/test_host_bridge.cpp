// tests/test_host_bridge.cpp: the part of a host app's bridge that every app has (`host_bridge.hpp`).
//
// Over the mocks of `lease_mock.hpp`: a module with a lifecycle alone is started and stopped as a Runtime does it, and
// the app's object lives around that. Proves:
// - one bridge in the process, and a module that does not start without it.
// - `wait_ready`: ready, refused at once with the alias, tried again until the timeout, refused where it may not block.
// - the states: failing once and not again in the lease's pause, ready with or without lost events, a new count for a
//   new start of the module.
// - the ends: the module's stop, the app's object first, a client that is used late.
#include "lease_mock.hpp"

#include <logos/sdk/host_bridge.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace lease_mock;
namespace host = logos::host;
using std::chrono::milliseconds;

// As the generated base class of a module without methods, events or configuration.
class Life {
public:
    virtual ~Life() = default;
    virtual void destroy() noexcept {}
};

// As the generated class: the accessors by their aliases are the lease here.
class Bridge final : public host::HostBridge {
public:
    static Result<std::unique_ptr<Bridge>> create(host::BridgeCallbacks callbacks, host::BridgeOptions options,
                                                  std::vector<std::string> aliases, std::string hint = {}) {
        std::vector<host::detail::BindingSpec> specs;
        for (std::string& a : aliases) specs.push_back({std::move(a), request(), hint});
        auto shared = std::make_shared<host::detail::BridgeShared>(std::move(specs), std::move(callbacks),
                                                                   std::move(options));
        if (auto r = slot().take(shared); !r) return unexpected(std::move(r).error());
        return std::unique_ptr<Bridge>(new Bridge(std::move(shared)));
    }
    static host::detail::BridgeSlot& slot() { return host::detail::slot_of<Bridge>(); }
    RouteLease lease(std::size_t i = 0) const { return shared_->lease(i); }

private:
    using HostBridge::HostBridge;
};

struct Told {
    std::string alias;
    host::BindingState s;
};

// An app: its bridge, what that told it, and the Runtime that starts and stops the bridge's module.
struct App {
    std::atomic<std::uint64_t> now{kT0};
    MockRc rc;
    std::mutex mu;
    std::vector<Told> told;
    std::function<void(std::string_view, const host::BindingState&)> also;  // in `on_state`, without the lock
    std::unique_ptr<Bridge> bridge;
    std::unique_ptr<provider::ProviderContext<Life>> module;

    explicit App(std::vector<std::string> aliases = {"a"}, milliseconds period = milliseconds(2),
                 std::string hint = {}) {
        rc.clock = &now;
        auto b = make(std::move(aliases), period, std::move(hint));
        CHECK(b.has_value());
        if (b) bridge = std::move(*b);
    }
    ~App() {
        stop();
        bridge.reset();
    }
    Result<std::unique_ptr<Bridge>> make(std::vector<std::string> aliases, milliseconds period, std::string hint = {}) {
        host::BridgeCallbacks cb;
        cb.on_state = [this](std::string_view alias, const host::BindingState& s) {
            {
                const std::lock_guard<std::mutex> lock(mu);
                told.push_back({std::string(alias), s});
            }
            if (also) also(alias, s);
        };
        host::BridgeOptions o;
        o.period = period;
        o.clock = [this] { return now.load(); };
        return Bridge::create(std::move(cb), std::move(o), std::move(aliases), std::move(hint));
    }
    // As a generated `_MODULE_init` does it.
    Result<void> start() {
        logos_module_init_input_t in{};
        in.runtime_control = &rc.binding;
        auto core = std::make_shared<detail::InstanceCore>(in, false);
        ModuleInit init;
        init.services = Services(core.get());
        auto m = host::detail::BridgeModule<Life>::start(Bridge::slot(), init);
        if (!m) return unexpected(std::move(m).error());
        module = std::make_unique<provider::ProviderContext<Life>>(std::move(core), std::move(*m));
        return {};
    }
    // As the generated `_MODULE_destroy`.
    void stop() {
        if (!module) return;
        module->destroy_all();
        module.reset();
    }
    std::size_t count() {
        const std::lock_guard<std::mutex> lock(mu);
        return told.size();
    }
    Told last() {
        const std::lock_guard<std::mutex> lock(mu);
        return told.empty() ? Told{} : told.back();
    }
    bool tells(std::size_t n) {
        return eventually([&] { return count() >= n; });
    }
    // Waits for a renewal of binding `i` that runs, so that the clock may move on. A renewal that the mock has counted
    // is not yet one that the lease has taken in, and to the lease a clock that moves in between is time that it lost.
    void settled(std::size_t i = 0) { CHECK(bridge->lease(i).renew_if_due().has_value()); }
    // Moves the clock by a second at a time, with looks between, until `done`: how far that was, at most `limit`.
    std::optional<std::uint64_t> passes(std::uint64_t limit, const std::function<bool()>& done) {
        for (std::uint64_t gone = 0; gone <= limit; gone += 1000, now += 1000) {
            for (int i = 0; i < 8; ++i) {
                if (done()) return gone;
                std::this_thread::sleep_for(milliseconds(1));
            }
        }
        return std::nullopt;
    }
    // Long enough for several looks of each binding's thread.
    static void some_looks() { std::this_thread::sleep_for(milliseconds(40)); }
};

// Holds the threads that come to it until it is opened. A test makes it before its `App`, whose threads use it.
class Gate {
public:
    void hold() {
        std::unique_lock<std::mutex> lock(mu_);
        reached_ = true;
        cv_.notify_all();
        cv_.wait(lock, [&] { return open_; });
    }
    void wait_reached() {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [&] { return reached_; });
    }
    void open() {
        const std::lock_guard<std::mutex> lock(mu_);
        open_ = true;
        cv_.notify_all();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool reached_ = false;
    bool open_ = false;
};

std::string text(const Result<void>& r) { return r ? "ok" : r.error().message.value_or("(no message)"); }
ErrorCode code(const Result<void>& r) { return r ? ErrorCode::Ok : r.error().code; }

// --- One bridge, before the module ---------------------------------------------------------------------

TEST(host_bridge_is_one_in_the_process) {
    App app;
    auto second = app.make({"a"}, milliseconds(2));
    CHECK(!second.has_value() && second.error().code == ErrorCode::NotReady);
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    // The app's object has gone, although the module still runs.
    app.bridge.reset();
    auto next = app.make({"a"}, milliseconds(2));
    CHECK(next.has_value());
}

TEST(host_bridge_module_does_not_start_without_the_app) {
    App app;
    app.bridge.reset();
    const auto r = app.start();
    CHECK(code(r) == ErrorCode::NotReady);
    CHECK(text(r).find("create it before the Runtime starts") != std::string::npos);
    CHECK_EQ(app.rc.establishes.load(), 0);
}

TEST(host_bridge_module_does_not_start_after_the_app_ended_its_bridge) {
    App app;
    CHECK(app.start().has_value());
    auto first = std::move(app.module);
    app.bridge.reset();
    const auto r = app.start();
    CHECK(code(r) == ErrorCode::NotReady);
    CHECK_EQ(text(r), std::string("the app has destroyed its bridge"));
    first->destroy_all();
}

TEST(host_bridge_module_runs_once_at_a_time) {
    App app;
    CHECK(app.start().has_value());
    auto first = std::move(app.module);
    CHECK(code(app.start()) == ErrorCode::NotReady);
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());  // the first one's
    first->destroy_all();
    first.reset();
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
}

// --- `wait_ready` --------------------------------------------------------------------------------------

TEST(host_bridge_is_ready_once_every_binding_has_a_handle) {
    App app({"a", "b"});
    CHECK_EQ(text(app.bridge->wait_ready(milliseconds(20))), std::string("the bridge's module is not running"));
    CHECK(!app.bridge->lease().route().has_value());
    std::thread later([&] {
        std::this_thread::sleep_for(milliseconds(30));
        CHECK(app.start().has_value());
    });
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    later.join();
    CHECK_EQ(app.rc.handle_count(), std::size_t{2});
    CHECK(app.bridge->lease(0).route().has_value());
    CHECK(app.bridge->lease(1).route().has_value());
    CHECK(app.tells(2));
    const std::lock_guard<std::mutex> lock(app.mu);
    for (const Told& t : app.told) {
        CHECK(t.s.state == host::State::Ready);
        CHECK_EQ(t.s.count, std::uint64_t{1});
        CHECK(!t.s.events_may_be_missing);
        CHECK(!t.s.failure.has_value());
    }
    CHECK(app.told.size() == 2 && app.told[0].alias != app.told[1].alias);
}

TEST(host_bridge_refused_ends_the_wait_with_the_alias) {
    App app({"chain"}, milliseconds(2), "the hint");
    app.rc.establish_code = LOGOS_ERR_NOT_AUTHORISED;
    CHECK(app.start().has_value());
    const auto begun = std::chrono::steady_clock::now();
    const auto r = app.bridge->wait_ready(milliseconds(60'000));
    CHECK(std::chrono::steady_clock::now() - begun < milliseconds(30'000));
    CHECK(code(r) == ErrorCode::NotAuthorised);
    CHECK_EQ(text(r), std::string("chain: refused, or no decision could be obtained"));
    // The rules were changed: an old refusal does not answer a new wait.
    app.rc.establish_code = LOGOS_OK;
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
}

TEST(host_bridge_says_that_a_route_opened_and_its_handle_was_refused) {
    App app({"chain"}, milliseconds(2), "the hint");
    app.rc.materialize_code = LOGOS_ERR_NOT_AUTHORISED;
    CHECK(app.start().has_value());
    const auto r = app.bridge->wait_ready(milliseconds(60'000));
    CHECK(code(r) == ErrorCode::NotAuthorised);
    CHECK_EQ(text(r), std::string("chain: refused, or no decision could be obtained; the hint"));
}

TEST(host_bridge_waits_for_what_may_come_later) {
    App app({"a", "chain"});
    app.rc.establish_code = LOGOS_ERR_NOT_READY;
    CHECK(app.start().has_value());
    const auto r = app.bridge->wait_ready(milliseconds(50));
    CHECK(code(r) == ErrorCode::NotReady);
    CHECK_EQ(text(r).rfind("a: ", 0), std::size_t{0});
    CHECK(app.rc.establishes.load() >= 2);
    std::thread later([&] {
        std::this_thread::sleep_for(milliseconds(30));
        app.rc.establish_code = LOGOS_OK;
    });
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    later.join();
}

TEST(host_bridge_wait_takes_the_longest_time_there_is) {
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready((milliseconds::max)()).has_value());
}

TEST(host_bridge_wait_is_refused_where_it_may_not_block) {
    App app;
    app.also = [&](std::string_view, const host::BindingState&) {
        CHECK(code(app.bridge->wait_ready(milliseconds(5000))) == ErrorCode::NotReady);
    };
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    const NonBlockingThreadGuard mark;
    const auto r = app.bridge->wait_ready(milliseconds(5000));
    CHECK(code(r) == ErrorCode::NotReady);
    CHECK(!r.has_value() && r.error().own_refusal == OwnRefusal::Thread);
}

// --- The states ----------------------------------------------------------------------------------------

TEST(host_bridge_is_failing_once_until_a_renewal_succeeds) {
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    app.rc.renew_code = LOGOS_ERR_NOT_READY;
    app.now += kValidity - 5'500;  // due, and the handle lives on
    CHECK(app.tells(2));
    CHECK(app.last().s.state == host::State::Failing);
    CHECK(app.last().s.failure.has_value() && app.last().s.failure->code == ErrorCode::NotReady);
    CHECK_EQ(app.last().s.count, std::uint64_t{1});
    // In the lease's pause a use of it answers with the handle: neither ready, nor failing again.
    App::some_looks();
    CHECK(app.bridge->lease().route().has_value());
    CHECK_EQ(app.count(), std::size_t{2});
    CHECK(app.bridge->wait_ready(milliseconds(0)).has_value());  // a handle is what it waits for
    app.rc.renew_code = LOGOS_OK;
    app.now += 1'500;  // past the pause: a quarter of what was left
    CHECK(app.tells(3));
    CHECK(app.last().s.state == host::State::Ready);
    CHECK(!app.last().s.events_may_be_missing);
    CHECK_EQ(app.last().s.count, std::uint64_t{1});
    CHECK_EQ(app.rc.handle_count(), std::size_t{1});
}

TEST(host_bridge_tells_a_new_reason) {
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    app.rc.establish_code = LOGOS_ERR_NOT_READY;
    app.rc.revoke("route-1");
    app.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);
    CHECK(app.tells(2));
    CHECK(app.last().s.failure.has_value() && app.last().s.failure->code == ErrorCode::NotReady);
    app.rc.establish_code = LOGOS_ERR_NOT_AUTHORISED;
    CHECK(app.tells(3));
    CHECK(app.last().s.failure.has_value() && app.last().s.failure->code == ErrorCode::NotAuthorised);
    App::some_looks();
    CHECK_EQ(app.count(), std::size_t{3});
}

TEST(host_bridge_new_route_may_have_lost_events) {
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    std::atomic<std::uint64_t> heard{0};  // a subscription's end waits for its handler
    auto sub = app.bridge->lease().subscribe<Detail>("e", [&](const Detail& d) { heard = number_of(d); });
    CHECK(sub.has_value());
    app.rc.revoke("route-1");
    app.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);
    CHECK(app.tells(2));
    CHECK(app.last().s.state == host::State::Ready);
    CHECK(app.last().s.events_may_be_missing);
    CHECK_EQ(app.last().s.count, std::uint64_t{1});  // the subscription goes on
    CHECK_EQ(app.rc.handle(1).subscriptions(), std::size_t{1});
    app.rc.handle(1).deliver(numbered(7));
    CHECK(eventually([&] { return heard.load() == 7; }));
}

TEST(host_bridge_same_route_after_a_lost_connection_may_have_lost_events) {
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    app.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
    CHECK(app.tells(2));
    CHECK_EQ(app.rc.establishes.load(), 1);  // renewed: the route is the same one
    CHECK_EQ(app.rc.handle_count(), std::size_t{2});
    CHECK(app.last().s.state == host::State::Ready);
    CHECK(app.last().s.events_may_be_missing);
}

// A provider's Runtime takes the app's trust away and gives it back.
TEST(host_bridge_goes_on_after_a_lost_trust) {
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    std::atomic<std::uint64_t> heard{0};
    auto sub = app.bridge->lease().subscribe<Detail>("e", [&](const Detail& d) { heard = number_of(d); });
    CHECK(sub.has_value());
    app.rc.establish_code = LOGOS_ERR_NOT_AUTHORISED;
    app.rc.revoke("route-1");
    app.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);
    CHECK(app.tells(2));
    CHECK(app.last().s.state == host::State::Failing);
    CHECK(app.last().s.failure.has_value() && app.last().s.failure->code == ErrorCode::NotAuthorised);
    app.rc.establish_code = LOGOS_OK;
    CHECK(app.tells(3));
    CHECK(app.last().s.state == host::State::Ready);
    CHECK(app.last().s.events_may_be_missing);
    CHECK_EQ(app.last().s.count, std::uint64_t{1});
    app.rc.handle(1).deliver(numbered(8));
    CHECK(eventually([&] { return heard.load() == 8; }));
}

TEST(host_bridge_new_handle_beside_a_live_one_loses_nothing) {
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    app.rc.replace_handles(true);
    app.now += kValidity - 5'500;
    CHECK(eventually([&] { return app.rc.handle_count() == 2; }));
    app.rc.replace_handles(false);
    App::some_looks();
    CHECK_EQ(app.count(), std::size_t{1});
}

TEST(host_bridge_hears_of_a_handle_that_the_apps_own_call_found_dead) {
    App app({"a"}, std::chrono::hours(1));  // its own next look is far away
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    app.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
    CHECK(app.bridge->lease().route().has_value());
    CHECK(app.tells(2));
    CHECK(app.last().s.events_may_be_missing);
}

TEST(host_bridge_wake_looks_at_once) {
    App app({"a"}, std::chrono::hours(1));
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    app.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
    App::some_looks();
    CHECK_EQ(app.count(), std::size_t{1});
    app.bridge->wake();
    CHECK(app.tells(2));
}

TEST(host_bridge_callback_may_use_the_bridge_and_holds_up_no_other_binding) {
    Gate gate;
    std::atomic<bool> held{false};
    App app({"a", "b"});
    app.also = [&](std::string_view alias, const host::BindingState&) {
        app.bridge->wake();
        CHECK(app.bridge->lease(alias == "a" ? 0 : 1).route().has_value());
        if (alias == "a" && !held.exchange(true)) gate.hold();
    };
    CHECK(app.start().has_value());
    gate.wait_reached();
    CHECK(app.tells(2));
    const int before = app.rc.renews.load();
    app.now += kValidity - 5'500;
    CHECK(eventually([&] { return app.rc.renews.load() > before; }));  // b's: a's thread is in the callback
    gate.open();
}

#if LOGOS_SDK_EXCEPTIONS
TEST(host_bridge_goes_on_after_a_callback_that_throws) {
    App app;
    app.also = [&](std::string_view, const host::BindingState&) { throw std::runtime_error("the app's"); };
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    app.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
    CHECK(app.tells(2));
    CHECK(app.bridge->lease().route().has_value());
}
#endif

// --- What an app that only listens has of it -----------------------------------------------------------

TEST(host_bridge_keeps_a_route_that_only_listens) {
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    std::atomic<int> heard{0};
    auto sub = app.bridge->lease().subscribe<Detail>("e", [&](const Detail&) { heard.fetch_add(1); });
    CHECK(sub.has_value());
    for (int i = 1; i <= 4; ++i) {  // past the end that the first answer gave, three times over
        app.now += kValidity - 5'500;
        CHECK(eventually([&] { return app.rc.renews.load() == i; }));
        app.rc.handle(0).deliver(numbered(static_cast<std::uint64_t>(i)));
        CHECK(eventually([&] { return heard.load() == i; }));
        app.settled();
    }
    CHECK_EQ(app.rc.handle_count(), std::size_t{1});
    CHECK_EQ(app.rc.handle(0).subscriptions(), std::size_t{1});
    CHECK_EQ(app.rc.establishes.load(), 1);
    CHECK_EQ(app.count(), std::size_t{1});
}

TEST(host_bridge_slow_renewal_holds_up_no_other_route) {
    Gate gate;
    std::atomic<std::thread::id> held{};
    std::atomic<std::thread::id> of_a{};  // the binding's own thread, on which `on_state` runs
    App app({"a", "b"});
    app.also = [&](std::string_view alias, const host::BindingState&) {
        if (alias == "a") of_a = std::this_thread::get_id();
    };
    app.rc.before_blocking = [&](std::string_view method) {
        std::thread::id none{};
        if (method == "renew_route" && held.compare_exchange_strong(none, std::this_thread::get_id())) gate.hold();
    };
    CHECK(app.start().has_value());
    CHECK(app.tells(2));
    for (int i = 1; i <= 4; ++i) {
        app.now += kValidity - 5'500;
        gate.wait_reached();
        // The other route's: the one that is held has not been counted yet.
        CHECK(eventually([&] { return app.rc.renews.load() == i; }));
        app.settled(held.load() == of_a.load() ? 1 : 0);
    }
    CHECK_EQ(app.rc.establishes.load(), 2);
    CHECK_EQ(app.count(), std::size_t{2});
    gate.open();
}

TEST(host_bridge_tells_the_end_of_a_subscription_that_overflows) {
    Gate gate;
    std::atomic<int> ends{0};
    std::atomic<int> why{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    auto sub = app.bridge->lease().subscribe<Detail>(
        "e", [&](const Detail&) { gate.hold(); },
        [&](ErrorCode c) {
            why = static_cast<int>(c);
            ends.fetch_add(1);
        },
        false, 2);
    CHECK(sub.has_value());
    app.rc.handle(0).deliver(numbered(1));
    gate.wait_reached();
    for (std::uint64_t i = 2; i <= 5; ++i) app.rc.handle(0).deliver(numbered(i));
    gate.open();
    CHECK(eventually([&] { return ends.load() == 1; }));
    CHECK_EQ(why.load(), static_cast<int>(ErrorCode::Module));
    App::some_looks();
    CHECK_EQ(ends.load(), 1);
    CHECK_EQ(app.count(), std::size_t{1});  // the route lives: this is the subscription's own
}

// The lease's rule (R6), by the bridge's looks alone: no call and no other use of the lease comes.
struct Refusing {
    explicit Refusing(logos_error_code_t with) { g_subscribe_code = with; }
    ~Refusing() { g_subscribe_code = LOGOS_OK; }
};

TEST(host_bridge_ends_a_subscription_that_stays_refused) {
    std::atomic<int> ends{0};
    std::atomic<int> why{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    auto sub = app.bridge->lease().subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode c) {
        why = static_cast<int>(c);
        ends.fetch_add(1);
    });
    CHECK(sub.has_value());
    const int asked = g_subscribes.load();
    const Refusing refusing(LOGOS_ERR_NOT_AUTHORISED);
    app.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
    const auto after = app.passes(40'000, [&] { return ends.load() == 1; });
    CHECK(after.has_value() && *after >= kLeaseCarryEndMs);
    CHECK(g_subscribes.load() - asked >= kLeaseCarryRefusals);
    CHECK_EQ(why.load(), static_cast<int>(LOGOS_ERR_NOT_AUTHORISED));
    App::some_looks();
    CHECK_EQ(ends.load(), 1);
    // The route is in order, and the state says so: the subscription's end is the only sign.
    CHECK(app.last().s.state == host::State::Ready);
    CHECK_EQ(app.last().s.count, std::uint64_t{1});
}

TEST(host_bridge_carries_a_subscription_past_a_short_refusal) {
    std::atomic<int> ends{0};
    std::atomic<std::uint64_t> heard{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    auto sub = app.bridge->lease().subscribe<Detail>("e", [&](const Detail& d) { heard = number_of(d); },
                                                     [&](ErrorCode) { ends.fetch_add(1); });
    CHECK(sub.has_value());
    const int asked = g_subscribes.load();
    {
        const Refusing refusing(LOGOS_ERR_NOT_READY);
        app.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
        CHECK(app.passes(10'000, [&] { return g_subscribes.load() >= asked + 2; }).has_value());
    }
    CHECK(app.passes(10'000, [&] { return app.rc.handle(1).subscriptions() == 1; }).has_value());
    app.rc.handle(1).deliver(numbered(5));
    CHECK(eventually([&] { return heard.load() == 5; }));
    CHECK_EQ(ends.load(), 0);
}

TEST(host_bridge_subscription_may_go_inside_its_own_handler) {
    std::optional<Subscription> sub;
    std::atomic<int> heard{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    auto made = app.bridge->lease().subscribe<Detail>("e", [&](const Detail&) {
        CHECK(sub->unsubscribe().has_value());
        heard.fetch_add(1);
    });
    CHECK(made.has_value());
    sub = std::move(*made);
    app.rc.handle(0).deliver(numbered(1));
    CHECK(eventually([&] { return heard.load() == 1; }));
    app.rc.handle(0).deliver(numbered(2));
    app.stop();
    CHECK_EQ(heard.load(), 1);
}

// --- The ends --------------------------------------------------------------------------------------------

TEST(host_bridge_counts_the_starts_of_its_module) {
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    CHECK(app.tells(1));
    const RouteLease old = app.bridge->lease();
    CHECK(old.route().has_value());
    app.stop();
    CHECK(eventually([&] { return app.rc.closes.load() == 1; }));
    CHECK(!app.bridge->lease().route().has_value());
    const std::size_t at_stop = app.count();
    App::some_looks();
    CHECK_EQ(app.count(), at_stop);  // the stop is not a failure of the binding
    CHECK_EQ(at_stop, std::size_t{1});
    CHECK(app.start().has_value());
    CHECK(app.tells(2));
    CHECK(app.last().s.state == host::State::Ready);
    CHECK_EQ(app.last().s.count, std::uint64_t{2});
    CHECK(!app.last().s.events_may_be_missing);
    CHECK(app.bridge->lease().route().has_value());
    const auto late = old.route();
    CHECK(!late.has_value() && late.error().code == ErrorCode::NotReady);
}

// The Runtime deletes the module at its stop, and an app's thread may still be on its way out of a call.
TEST(host_bridge_keeps_what_a_late_client_points_to) {
    Gate gate;
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    const std::weak_ptr<detail::InstanceCore> core = app.module->core;
    app.rc.before_blocking = [&](std::string_view method) {
        if (method == "renew_route") gate.hold();
    };
    const RouteLease lease = app.bridge->lease();
    std::thread user([&] { CHECK(!lease.renew_now().has_value()); });
    gate.wait_reached();
    std::thread stopper([&] { app.stop(); });
    App::some_looks();
    gate.open();
    user.join();
    stopper.join();
    CHECK(!core.expired());
    CHECK(!lease.route().has_value());
    app.bridge.reset();
    CHECK(core.expired());
}

TEST(host_bridge_may_go_before_its_module) {
    App app({"a", "b"});
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    app.bridge.reset();
    const std::size_t at_end = app.count();
    CHECK_EQ(app.rc.closes.load(), 2);
    App::some_looks();
    CHECK_EQ(app.count(), at_end);
    app.stop();
    CHECK_EQ(app.rc.closes.load(), 2);
}

TEST(host_bridge_ends_a_wait_and_an_open_that_is_under_way) {
    Gate gate;
    App app;
    app.rc.before_blocking = [&](std::string_view method) {
        if (method == "establish_route") gate.hold();
    };
    CHECK(app.start().has_value());  // it does not wait for the route
    gate.wait_reached();
    std::thread waiting([&] {
        CHECK_EQ(text(app.bridge->wait_ready(milliseconds(200))), std::string("the bridge's module is not running"));
    });
    std::thread stopper([&] { app.stop(); });
    waiting.join();
    gate.open();
    stopper.join();
    CHECK(eventually([&] { return app.rc.closes.load() == 1; }));  // the route that nobody uses
    CHECK_EQ(app.count(), std::size_t{0});
}

}  // namespace
