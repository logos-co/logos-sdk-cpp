// tests/test_host_bridge.cpp: the part of a host app's bridge that every app has (`host_bridge.hpp`).
//
// Over the mocks of `lease_mock.hpp`: a module with a lifecycle alone is started and stopped as a Runtime does it, and
// the app's object lives around that. Proves:
// - one bridge in the process, and a module that does not start without it.
// - `wait_ready`: ready, refused at once with the alias, tried again until the timeout, refused where it may not block.
// - the states: failing once and not again in the lease's pause, ready with or without lost events, a new count for a
//   new start of the module.
// - the window: an app's thread that is marked never waits, whatever the worker or the Runtime waits for; what the
//   bridge's worker runs, drops and ends, and where; subscriptions and calls that are made and ended without waiting.
// - the ends: the module's stop, the app's object first, a client that is used late, all of it at once.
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

// As a typed client of a contract with one method and one event.
class Client {
public:
    explicit Client(RouteLease lease) : route_(std::move(lease)) {}
    Result<Detail> read() const { return route_.call_typed<Detail, Detail>("read", Detail{}); }
    template <class OnDone>
    Result<PreparedCall> prepare_read(std::optional<std::uint64_t> timeout_ms, OnDone&& on_done) const {
        return route_.prepare_typed<Detail, Detail>("read", Detail{}, timeout_ms, std::forward<OnDone>(on_done));
    }
    template <class OnEvent>
    Result<Subscription> subscribe_e(OnEvent&& on_event, EndCallback on_end, std::size_t delivery_bound) const {
        return route_.subscribe<Detail>("e", std::forward<OnEvent>(on_event), std::move(on_end), false, delivery_bound);
    }

private:
    ClientRoute route_;
};

// As the generated class: the accessors by their aliases are the lease and the client here.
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
    Client client(std::size_t i = 0) const { return Client(shared_->lease(i)); }
    template <class OnEvent>
    Result<host::Subscription> subscribe(OnEvent&& on_event, EndCallback on_end = {},
                                         std::size_t delivery_bound = kMaxSubscriptionDeliveries) const {
        return shared_->subscribe<Client>(0, std::forward<OnEvent>(on_event), std::move(on_end),
                                          [delivery_bound](const auto& c, auto handler, EndCallback end) {
                                              return c.subscribe_e(std::move(handler), std::move(end), delivery_bound);
                                          });
    }
    template <class OnAnswer>
    Result<host::Call> call(OnAnswer&& on_answer, std::optional<std::uint64_t> timeout_ms = 5'000) const {
        return shared_->call<Client, Detail>(0, std::forward<OnAnswer>(on_answer),
                                             [timeout_ms](const auto& c, auto handler) {
                                                 return c.prepare_read(timeout_ms, std::move(handler));
                                             });
    }
    // What a generated `events()` object holds.
    std::shared_ptr<host::detail::BridgeShared> part() const { return shared_; }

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

// --- The app's window, and the bridge's worker -----------------------------------------------------------

// While this is `on`, the handles' answers to `what` wait at the gate; to everything, if that is empty. A test makes it
// before its `App`.
struct Holding {
    Gate& gate;
    const std::string what;
    std::atomic<bool> on{false};
    const std::function<void(std::string_view)> hold = [this](std::string_view w) {
        if (on.load() && (what.empty() || w == what)) gate.hold();
    };
    explicit Holding(Gate& g, std::string w = {}) : gate(g), what(std::move(w)) { g_before_answer = &hold; }
    ~Holding() { g_before_answer = nullptr; }
    Holding(const Holding&) = delete;
    Holding& operator=(const Holding&) = delete;
};

// Runs `f` on a thread that is marked as the app's window: whether it came back while the gate was closed.
bool window_does(Gate& gate, const std::function<void()>& f) {
    std::atomic<bool> back{false};
    std::thread window([&] {
        const host::WindowThread mark;
        f();
        back = true;
    });
    const bool came = eventually([&] { return back.load(); });
    if (!came) gate.open();
    window.join();
    return came;
}

// Says on which thread it was destroyed.
struct Traced {
    std::shared_ptr<std::atomic<std::thread::id>> on;
    std::unique_ptr<int> once = std::make_unique<int>(0);  // empty in what was moved from
    explicit Traced(std::shared_ptr<std::atomic<std::thread::id>> to) : on(std::move(to)) {}
    Traced(Traced&&) = default;
    ~Traced() {
        if (once) *on = std::this_thread::get_id();
    }
};
std::shared_ptr<std::atomic<std::thread::id>> no_thread() { return std::make_shared<std::atomic<std::thread::id>>(); }

std::thread::id worker_of(const App& app) {
    std::atomic<std::thread::id> id{};
    CHECK(app.bridge->on_worker([&] { id = std::this_thread::get_id(); }).has_value());
    CHECK(eventually([&] { return id.load() != std::thread::id{}; }));
    return id.load();
}

TEST(host_bridge_window_waits_for_nothing_that_the_worker_waits_for) {
    for (const char* held : {"call", "subscribe"}) {
        Gate gate;
        Holding holding(gate, held);
        std::atomic<int> jobs{0};
        App app;
        CHECK(app.start().has_value());
        CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
        holding.on = true;
        // On the binding that the window uses too.
        CHECK(app.bridge->on_worker([&] {
            const auto c = app.bridge->client();
            if (std::string_view(held) == "call") {
                CHECK(c.read().has_value());
            } else {
                CHECK(c.subscribe_e([](const Detail&) {}, {}, 8).has_value());
            }
            jobs.fetch_add(1);
        }).has_value());
        gate.wait_reached();
        std::atomic<int> answers{0};
        std::optional<PreparedCall> call;
        CHECK(window_does(gate, [&] {
            const auto c = app.bridge->client();
            auto p = c.prepare_read(5'000, [&](Result<Detail> r) { answers.fetch_add(r.has_value() ? 1 : 100); });
            CHECK(p.has_value());
            if (p) {
                CHECK(p->submit().has_value());
                call = std::move(*p);
            }
            const auto blocking = c.read();
            CHECK(!blocking.has_value() && blocking.error().code == ErrorCode::NotReady);
            app.bridge->wake();
            CHECK(app.bridge->on_worker([&] { jobs.fetch_add(1); }).has_value());
            auto sub = app.bridge->subscribe([](const Detail&) {});
            CHECK(sub.has_value() && *sub);
            if (sub) sub->end();
        }));
        CHECK_EQ(jobs.load(), 0);
        CHECK(call.has_value());
        gate.open();
        CHECK(eventually([&] { return jobs.load() == 2; }));
        CHECK_EQ(app.rc.establishes.load(), 2);  // the window's route and the worker's
        CHECK_EQ(app.rc.handle(0).calls.load(), 0);
        // The subscription that was ended before it was made is none.
        (void)worker_of(app);
        CHECK_EQ(app.rc.handle(1).subscriptions(), std::size_t{0});
        call.reset();
    }
}

TEST(host_bridge_subscribes_for_the_window) {
    Gate gate;
    Holding holding(gate, "subscribe");
    std::atomic<std::uint64_t> heard{0};
    std::atomic<int> ends{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    const std::thread::id worker = worker_of(app);
    holding.on = true;
    host::Subscription sub;
    CHECK(window_does(gate, [&] {
        auto made = app.bridge->subscribe([&](const Detail& d) { heard = number_of(d); },
                                          [&](ErrorCode) { ends.fetch_add(1); });
        CHECK(made.has_value());
        if (made) sub = std::move(*made);
    }));
    CHECK(static_cast<bool>(sub));
    gate.wait_reached();
    gate.open();
    CHECK(eventually([&] { return app.rc.handle(1).subscriptions() == 1; }));
    CHECK(g_subscribed_on.load() == worker);
    app.rc.handle(1).deliver(numbered(7));
    CHECK(eventually([&] { return heard.load() == 7; }));
    // The author's end is no news for the author.
    sub.end();
    CHECK(!sub);
    CHECK(eventually([&] { return app.rc.handle(1).subscriptions() == 0; }));
    CHECK_EQ(ends.load(), 0);
}

TEST(host_bridge_tells_the_window_of_a_refused_subscribe) {
    std::atomic<int> ends{0}, why{0};
    std::atomic<std::thread::id> on{};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    const std::thread::id worker = worker_of(app);
    host::Subscription sub;
    {
        Gate gate;
        const Refusing refusing(LOGOS_ERR_NOT_AUTHORISED);
        CHECK(window_does(gate, [&] {
            auto made = app.bridge->subscribe([](const Detail&) {}, [&](ErrorCode c) {
                why = static_cast<int>(c);
                on = std::this_thread::get_id();
                ends.fetch_add(1);
            });
            CHECK(made.has_value());
            if (made) sub = std::move(*made);
        }));
        CHECK(eventually([&] { return ends.load() == 1; }));
    }
    CHECK_EQ(why.load(), static_cast<int>(LOGOS_ERR_NOT_AUTHORISED));
    CHECK(on.load() == worker);
    CHECK(!sub);
    sub.end();
    (void)worker_of(app);
    CHECK_EQ(ends.load(), 1);
}

TEST(host_bridge_tells_the_window_of_a_subscription_that_ends_by_itself) {
    std::atomic<int> ends{0}, why{0}, heard{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    auto sub = app.bridge->subscribe([&](const Detail&) { heard.fetch_add(1); }, [&](ErrorCode c) {
        why = static_cast<int>(c);
        ends.fetch_add(1);
    });
    CHECK(sub.has_value() && *sub);
    CHECK(eventually([&] { return app.rc.handle(1).subscriptions() == 1; }));
    app.rc.handle(1).end_subscriptions(LOGOS_ERR_NOT_AUTHORISED);
    CHECK(eventually([&] { return ends.load() == 1; }));
    CHECK_EQ(why.load(), static_cast<int>(LOGOS_ERR_NOT_AUTHORISED));
    CHECK(!*sub);
    // The app subscribes again, and the old one goes.
    sub = app.bridge->subscribe([&](const Detail&) { heard.fetch_add(1); });
    CHECK(sub.has_value() && *sub);
    CHECK(eventually([&] { return app.rc.handle(1).subscriptions() == 1; }));
    app.rc.handle(1).deliver(numbered(1));
    CHECK(eventually([&] { return heard.load() == 1; }));
    CHECK_EQ(ends.load(), 1);
}

TEST(host_bridge_window_ends_a_subscription_while_the_runtime_stands_still) {
    Gate gate;
    Holding holding(gate, "unsubscribe");
    std::atomic<int> heard{0}, ends{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    auto sub = app.bridge->subscribe([&](const Detail&) { heard.fetch_add(1); }, [&](ErrorCode) { ends.fetch_add(1); });
    CHECK(sub.has_value());
    CHECK(eventually([&] { return app.rc.handle(1).subscriptions() == 1; }));
    app.rc.handle(1).deliver(numbered(1));
    CHECK(eventually([&] { return heard.load() == 1; }));
    holding.on = true;
    CHECK(window_does(gate, [&] { *sub = {}; }));
    gate.wait_reached();
    // The binding has it still: an event and an end that come now are for nobody.
    app.rc.handle(1).deliver(numbered(2));
    app.rc.handle(1).end_subscriptions(LOGOS_ERR_MODULE);
    App::some_looks();
    CHECK_EQ(heard.load(), 1);
    gate.open();
    (void)worker_of(app);
    CHECK_EQ(heard.load(), 1);
    CHECK_EQ(ends.load(), 0);
}

TEST(host_bridge_ended_subscription_is_silent_before_the_worker_comes_to_it) {
    Gate gate;
    std::atomic<int> heard{0}, ends{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    auto sub = app.bridge->subscribe([&](const Detail&) { heard.fetch_add(1); }, [&](ErrorCode) { ends.fetch_add(1); });
    CHECK(sub.has_value());
    CHECK(eventually([&] { return app.rc.handle(1).subscriptions() == 1; }));
    CHECK(app.bridge->on_worker([&] { gate.hold(); }).has_value());
    gate.wait_reached();
    CHECK(window_does(gate, [&] { sub->end(); }));
    // Nobody has told the SDK: only the bridge knows that this is for nobody.
    app.rc.handle(1).deliver(numbered(1));
    app.rc.handle(1).end_subscriptions(LOGOS_ERR_MODULE);
    App::some_looks();
    CHECK_EQ(heard.load(), 0);
    CHECK_EQ(ends.load(), 0);
    gate.open();
}

// What a window shows, which is gone when the window is.
struct Window {
    std::vector<std::uint64_t> shown = std::vector<std::uint64_t>(1, 0);
    host::Subscription sub;
};

TEST(host_bridge_window_goes_while_its_handler_runs_and_the_runtime_stands_still) {
    Gate gate, in_handler;
    Holding holding(gate, "unsubscribe");
    std::atomic<int> begun{0}, finished{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    auto window = std::make_shared<Window>();
    auto made = app.bridge->subscribe([&, weak = std::weak_ptr<Window>(window)](const Detail& d) {
        begun.fetch_add(1);
        in_handler.hold();
        if (const auto w = weak.lock()) w->shown.at(0) = number_of(d);
        finished.fetch_add(1);
    });
    CHECK(made.has_value());
    if (made) window->sub = std::move(*made);
    CHECK(eventually([&] { return app.rc.handle(1).subscriptions() == 1; }));
    app.rc.handle(1).deliver(numbered(1));
    app.rc.handle(1).deliver(numbered(2));
    in_handler.wait_reached();
    holding.on = true;
    CHECK(window_does(gate, [&] { window.reset(); }));
    CHECK_EQ(finished.load(), 0);
    in_handler.open();
    CHECK(eventually([&] { return finished.load() == 1; }));
    gate.open();
    (void)worker_of(app);
    CHECK_EQ(begun.load(), 1);  // the second event was for nobody
}

// The prepared call `i` on the window's handle; the test that asks has made it.
MockCall& window_call(App& app, std::size_t i) {
    MockCall* const c = app.rc.handle(0).prepared_call(i);
    CHECK(c != nullptr);
    static MockCall none;
    return c != nullptr ? *c : none;
}

const std::vector<std::uint8_t>& an_answer() {
    static const std::vector<std::uint8_t> bytes = encode_unchecked(Detail{});
    return bytes;
}

TEST(host_bridge_calls_for_the_window) {
    Gate gate;
    Holding holding(gate, "call");
    std::atomic<int> answers{0}, failures{0}, why{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    holding.on = true;
    CHECK(app.bridge->on_worker([&] { (void)app.bridge->client().read(); }).has_value());
    gate.wait_reached();
    host::Call first, second;
    const auto on_answer = [&](Result<Detail> r) {
        if (!r) why = static_cast<int>(r.error().code);
        (r ? answers : failures).fetch_add(1);
    };
    CHECK(window_does(gate, [&] {
        for (host::Call* const to : {&first, &second}) {
            auto made = app.bridge->call(on_answer);
            CHECK(made.has_value());
            if (made) *to = std::move(*made);
        }
    }));
    CHECK(first && second);
    CHECK(window_call(app, 0).submitted.load() && window_call(app, 1).submitted.load());
    CHECK(window_call(app, 0).answer(LOGOS_OK, an_answer()));
    CHECK_EQ(answers.load(), 1);
    CHECK(!first && second);
    CHECK(window_call(app, 1).answer(LOGOS_ERR_TIMEOUT));
    CHECK_EQ(failures.load(), 1);
    CHECK_EQ(why.load(), static_cast<int>(LOGOS_ERR_TIMEOUT));
    CHECK(!second);
    // The end of a call that is over waits for nothing either, and one that takes another's place ends that one.
    CHECK(window_does(gate, [&] {
        first.end();
        auto third = app.bridge->call(on_answer);
        CHECK(third.has_value());
        if (third) second = std::move(*third);
        second = {};
    }));
    CHECK(window_call(app, 2).cancelled.load());
    gate.open();
    for (std::size_t i = 0; i < 3; ++i) CHECK(eventually([&] { return window_call(app, i).released.load(); }));
    CHECK_EQ(answers.load() + failures.load(), 2);
    // Made in a job it goes on the window's route too, so it waits for nothing there either.
    CHECK(app.bridge->on_worker([&] { CHECK(app.bridge->call(on_answer).has_value()); }).has_value());
    (void)worker_of(app);
    CHECK(app.rc.handle(0).prepared_call(3) != nullptr);
}

TEST(host_bridge_window_gives_up_a_call_while_the_runtime_stands_still) {
    Gate gate;
    Holding holding(gate, "release");
    std::atomic<int> answers{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    auto call = app.bridge->call([&](Result<Detail>) { answers.fetch_add(1); });
    CHECK(call.has_value() && *call);
    holding.on = true;
    CHECK(window_does(gate, [&] {
        *call = {};
        CHECK(window_call(app, 0).cancelled.load());  // at once: nobody waits for the answer any more
    }));
    gate.wait_reached();
    // The binding has it still: an answer that comes now is for nobody.
    CHECK(window_call(app, 0).answer(LOGOS_OK, an_answer()));
    CHECK_EQ(answers.load(), 0);
    gate.open();
    (void)worker_of(app);
    CHECK(window_call(app, 0).released.load());
    CHECK_EQ(answers.load(), 0);
}

TEST(host_bridge_call_that_was_given_up_is_silent_before_the_worker_comes_to_it) {
    Gate gate;
    std::atomic<int> answers{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    // More than the jobs that may wait: an end is never refused.
    CHECK(app.bridge->on_worker([&] { gate.hold(); }).has_value());
    gate.wait_reached();
    for (std::size_t i = 0; i < host::detail::kMostJobs; ++i) CHECK(app.bridge->on_worker([] {}).has_value());
    CHECK(code(app.bridge->on_worker([] {})) == ErrorCode::NotReady);
    auto call = app.bridge->call([&](Result<Detail>) { answers.fetch_add(1); });
    CHECK(call.has_value() && *call);
    CHECK(window_does(gate, [&] { call->end(); }));
    CHECK(!*call);
    CHECK(window_call(app, 0).cancelled.load());
    CHECK(!window_call(app, 0).released.load());
    CHECK(window_call(app, 0).answer(LOGOS_ERR_CANCELLED));
    CHECK_EQ(answers.load(), 0);
    gate.open();
    CHECK(eventually([&] { return window_call(app, 0).released.load(); }));
}

TEST(host_bridge_window_goes_while_its_answer_is_handled) {
    struct Screen {
        std::vector<int> shown = std::vector<int>(1, 0);
        host::Call call;
    };
    Gate in_handler;
    std::atomic<int> finished{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    auto screen = std::make_shared<Screen>();
    auto made = app.bridge->call([&, weak = std::weak_ptr<Screen>(screen)](Result<Detail>) {
        in_handler.hold();
        if (const auto s = weak.lock()) s->shown.at(0) = 1;
        finished.fetch_add(1);
    });
    CHECK(made.has_value());
    if (made) screen->call = std::move(*made);
    std::thread provider([&] { CHECK(window_call(app, 0).answer(LOGOS_OK, an_answer())); });
    in_handler.wait_reached();
    CHECK(window_does(in_handler, [&] { screen.reset(); }));
    CHECK_EQ(finished.load(), 0);
    App::some_looks();
    CHECK(!window_call(app, 0).released.load());  // the worker waits for the handler
    in_handler.open();
    provider.join();
    CHECK(eventually([&] { return window_call(app, 0).released.load(); }));
    CHECK_EQ(finished.load(), 1);
}

TEST(host_bridge_call_may_go_inside_its_own_handler) {
    std::optional<host::Call> call;
    std::atomic<int> answers{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    auto made = app.bridge->call([&](Result<Detail>) {
        call.reset();
        answers.fetch_add(1);
    });
    CHECK(made.has_value());
    if (made) call = std::move(*made);
    CHECK(window_call(app, 0).answer(LOGOS_OK, an_answer()));
    CHECK_EQ(answers.load(), 1);
    CHECK(eventually([&] { return window_call(app, 0).released.load(); }));
}

TEST(host_bridge_call_waits_on_no_thread) {
    Gate gate;
    std::atomic<int> answers{0};
    App app({"a"}, milliseconds(60'000));  // no look of the bridge comes between
    const auto why = [&](std::uint64_t timeout_ms) {
        const auto made = app.bridge->call([&](Result<Detail>) { answers.fetch_add(1); }, timeout_ms);
        return made ? ErrorCode::Ok : made.error().code;
    };
    CHECK(why(5'000) == ErrorCode::NotReady);  // the module does not run
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    app.now += kValidity - 8'000;  // less than the call may take, and this thread is not marked
    CHECK(why(10'000) == ErrorCode::NotReady);
    CHECK_EQ(app.rc.renews.load(), 0);
    CHECK(eventually([&] { return app.rc.prepared_of("renew_route") == 1; }));
    app.rc.complete(0);
    CHECK(eventually([&] { return why(10'000) == ErrorCode::Ok; }));
    app.stop();
    CHECK(why(5'000) == ErrorCode::NotReady);
    CHECK_EQ(answers.load(), 0);
}

TEST(host_bridge_ends_a_call_wherever_its_object_goes) {
    Gate gate;
    std::atomic<int> answers{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    const auto made = [&] {
        auto c = app.bridge->call([&](Result<Detail>) { answers.fetch_add(1); });
        CHECK(c.has_value());
        return c ? std::move(*c) : host::Call();
    };
    // In a job that has run.
    CHECK(app.bridge->on_worker([c = made()] {}).has_value());
    CHECK(eventually([&] { return window_call(app, 0).released.load(); }));
    // In one that is dropped at the stop, and in one that is refused after it.
    CHECK(app.bridge->on_worker([&] { gate.hold(); }).has_value());
    gate.wait_reached();
    CHECK(app.bridge->on_worker([c = made()] {}).has_value());
    host::Call kept = made(), late = made();
    app.stop();
    CHECK(code(app.bridge->on_worker([c = std::move(kept)] {})) == ErrorCode::NotReady);
    gate.open();
    for (std::size_t i = 1; i < 4; ++i) CHECK(eventually([&] { return window_call(app, i).released.load(); }));
    // After the bridge.
    app.bridge.reset();
    late.end();
    CHECK(!late);
    CHECK_EQ(answers.load(), 0);
}

TEST(host_bridge_answers_no_call_after_its_own_end) {
    std::atomic<int> answers{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    auto call = app.bridge->call([&](Result<Detail>) { answers.fetch_add(1); });
    CHECK(call.has_value());
    app.bridge.reset();  // the module still runs
    (void)window_call(app, 0).answer(LOGOS_OK, an_answer());
    CHECK_EQ(answers.load(), 0);
    if (call) call->end();
    CHECK(window_call(app, 0).released.load());
}

TEST(host_bridge_destroys_a_refused_job_on_the_worker) {
    Gate gate;
    App app;
    const auto before_start = no_thread();
    auto r = app.bridge->on_worker([t = Traced(before_start)] {});
    CHECK_EQ(text(r), std::string("the bridge's module is not running"));
    CHECK(code(r) == ErrorCode::NotReady);
    CHECK(app.start().has_value());
    const std::thread::id worker = worker_of(app);
    CHECK(eventually([&] { return before_start->load() == worker; }));

    CHECK(app.bridge->on_worker([&] { gate.hold(); }).has_value());
    gate.wait_reached();
    std::atomic<int> ran{0};
    for (std::size_t i = 0; i < host::detail::kMostJobs; ++i) {
        CHECK(app.bridge->on_worker([&] { ran.fetch_add(1); }).has_value());
    }
    const auto full = no_thread();
    r = app.bridge->on_worker([t = Traced(full), &ran] { ran.fetch_add(1); });
    CHECK_EQ(text(r), std::string("too many jobs wait for the bridge's worker"));
    CHECK(code(r) == ErrorCode::NotReady);
    const auto refused = app.bridge->subscribe([](const Detail&) {});
    CHECK(!refused.has_value() && refused.error().code == ErrorCode::NotReady);
    CHECK(full->load() == std::thread::id{});  // the worker is held, and nobody else ends it
    gate.open();
    CHECK(eventually([&] { return full->load() == worker; }));
    CHECK(eventually([&] { return ran.load() == static_cast<int>(host::detail::kMostJobs); }));
}

TEST(host_bridge_window_call_is_refused_while_a_longer_route_is_fetched) {
    Gate gate;
    App app({"a"}, milliseconds(60'000));  // no look of the bridge comes between
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    app.now += kValidity - 8'000;  // not due yet, and less than the call may take
    const auto calls = [&] {
        ErrorCode got = ErrorCode::Ok;
        CHECK(window_does(gate, [&] {
            const auto p = app.bridge->client().prepare_read(10'000, [](Result<Detail>) {});
            if (!p) got = p.error().code;
        }));
        return got;
    };
    CHECK(calls() == ErrorCode::NotReady);
    CHECK(eventually([&] { return app.rc.prepared_of("renew_route") == 1; }));
    CHECK(calls() == ErrorCode::NotReady);
    app.rc.complete(0);
    CHECK(eventually([&] { return calls() == ErrorCode::Ok; }));
    CHECK_EQ(app.rc.prepared_of("renew_route"), std::size_t{1});
}

TEST(host_bridge_worker_renews_no_route) {
    Gate gate;
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    // The worker has a route of its own, and is held.
    CHECK(app.bridge->on_worker([&] {
        CHECK(app.bridge->client().read().has_value());
        gate.hold();
    }).has_value());
    gate.wait_reached();
    for (int i = 1; i <= 4; ++i) {
        app.now += kValidity - 5'500;
        CHECK(eventually([&] { return app.rc.renews.load() == 2 * i; }));
        app.settled();
        App::some_looks();
    }
    CHECK_EQ(app.rc.establishes.load(), 2);
    CHECK_EQ(app.count(), std::size_t{1});
    gate.open();
}

TEST(host_bridge_wake_looks_at_the_workers_routes_too) {
    App app({"a"}, milliseconds(60'000));
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    CHECK(app.bridge->on_worker([&] { CHECK(app.bridge->client().read().has_value()); }).has_value());
    (void)worker_of(app);
    App::some_looks();
    app.now += kValidity - 5'500;
    App::some_looks();
    CHECK_EQ(app.rc.renews.load(), 0);
    app.bridge->wake();
    CHECK(eventually([&] { return app.rc.renews.load() == 2; }));
}

TEST(host_bridge_window_keeps_its_route_while_the_worker_waits_in_the_runtime) {
    for (const bool lost : {false, true}) {
        for (const char* held : {"call", "subscribe", "unsubscribe"}) {
            Gate gate;
            Holding holding(gate, held);
            App app;
            CHECK(app.start().has_value());
            CHECK(app.tells(1));
            auto sub = app.bridge->subscribe([](const Detail&) {});
            CHECK(sub.has_value());
            CHECK(eventually([&] { return app.rc.handle(1).subscriptions() == 1; }));
            holding.on = true;
            CHECK(app.bridge->on_worker([&] {
                const auto c = app.bridge->client();
                if (std::string_view(held) == "call") {
                    (void)c.read();
                } else {
                    (void)c.subscribe_e([](const Detail&) {}, {}, 8);  // made, and ended at once
                }
            }).has_value());
            gate.wait_reached();
            if (lost) {
                // The worker's route gets a new handle, and moves the subscription: that waits for the operation.
                app.rc.handle(1).end(LOGOS_ERR_TRANSPORT);
                CHECK(eventually([&] { return app.rc.handle_count() == 3; }));
                App::some_looks();
            }
            for (int i = 1; i <= 3; ++i) {
                app.now += kValidity - 5'500;
                const bool kept =
                    eventually([&] { return app.bridge->lease().left_ms().value_or(0) > kValidity - 1'000; });
                CHECK_EQ(std::string(kept ? "" : held), std::string());
            }
            CHECK(app.last().s.state == host::State::Ready);
            gate.open();
            (void)worker_of(app);
        }
    }
}

TEST(host_bridge_tells_a_failure_of_the_workers_route_by_the_job_alone) {
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    CHECK(app.bridge->on_worker([&] { CHECK(app.bridge->client().read().has_value()); }).has_value());
    (void)worker_of(app);
    app.rc.establish_code = LOGOS_ERR_NOT_READY;
    app.rc.revoke("route-2");
    app.rc.handle(1).end(LOGOS_ERR_NOT_AUTHORISED);
    App::some_looks();
    std::atomic<int> why{0};
    CHECK(app.bridge->on_worker([&] {
        const auto r = app.bridge->client().read();
        why = r ? 0 : static_cast<int>(r.error().code);
    }).has_value());
    (void)worker_of(app);
    CHECK_EQ(why.load(), static_cast<int>(LOGOS_ERR_NOT_READY));
    // The window's route is in order, and `on_state` speaks of that one.
    CHECK_EQ(app.count(), std::size_t{1});
    CHECK(app.bridge->client().read().has_value());
    // The bridge's subscriptions are on the worker's route: what they may have missed is told in the same place.
    app.rc.establish_code = LOGOS_OK;
    CHECK(app.passes(60'000, [&] { return app.count() >= 2; }).has_value());
    CHECK(app.last().s.state == host::State::Ready);
    CHECK(app.last().s.events_may_be_missing);
    CHECK_EQ(app.last().s.count, std::uint64_t{1});
    CHECK_EQ(app.rc.handle_count(), std::size_t{3});  // the window has its first one
    CHECK_EQ(app.rc.handle(0).released.load(), 0);
}

TEST(host_bridge_tells_what_happened_to_the_workers_route) {
    std::atomic<std::uint64_t> heard{0};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    auto sub = app.bridge->subscribe([&](const Detail& d) { heard = number_of(d); });
    CHECK(sub.has_value());
    CHECK(eventually([&] { return app.rc.handle(1).subscriptions() == 1; }));
    // Its connection is lost and comes back: only this route has the subscription.
    app.rc.handle(1).end(LOGOS_ERR_TRANSPORT);
    CHECK(app.tells(2));
    CHECK(app.last().s.state == host::State::Ready);
    CHECK(app.last().s.events_may_be_missing);
    CHECK_EQ(app.last().s.count, std::uint64_t{1});
    CHECK(eventually([&] { return app.rc.handle(2).subscriptions() == 1; }));
    app.rc.handle(2).deliver(numbered(3));
    CHECK(eventually([&] { return heard.load() == 3; }));
}

TEST(host_bridge_worker_runs_its_jobs_in_order) {
    Gate gate;
    std::mutex mu;
    std::vector<int> ran;
    const auto note = [&](int i) {
        const std::lock_guard<std::mutex> lock(mu);
        ran.push_back(i);
    };
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->on_worker([&] {
        gate.hold();
        note(1);
        CHECK(app.bridge->on_worker([&] { note(4); }).has_value());  // one given from inside a job
    }).has_value());
    gate.wait_reached();
    CHECK(app.bridge->on_worker([&] {
        note(2);
        CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());  // it may wait
    }).has_value());
    CHECK(app.bridge->on_worker([&] { note(3); }).has_value());
    gate.open();
    const auto count = [&] {
        const std::lock_guard<std::mutex> lock(mu);
        return ran.size();
    };
    CHECK(eventually([&] { return count() == 4; }));
    const std::lock_guard<std::mutex> lock(mu);
    CHECK(ran == (std::vector<int>{1, 2, 3, 4}));
}

#if LOGOS_SDK_EXCEPTIONS
TEST(host_bridge_goes_on_after_a_job_that_throws) {
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->on_worker([] { throw std::runtime_error("the app's"); }).has_value());
    CHECK(worker_of(app) != std::this_thread::get_id());
}
#endif

TEST(host_bridge_stop_drops_the_jobs_that_wait_and_waits_for_none) {
    Gate gate;
    std::atomic<int> finished{0}, dropped_ran{0};
    std::atomic<int> late{0};
    App app;
    CHECK(app.start().has_value());
    const std::thread::id worker = worker_of(app);
    CHECK(app.bridge->on_worker([&] {
        gate.hold();
        const auto r = app.bridge->client().read();
        late = r ? 0 : static_cast<int>(r.error().code);
        finished.fetch_add(1);
    }).has_value());
    gate.wait_reached();
    const auto dropped = no_thread();
    CHECK(app.bridge->on_worker([t = Traced(dropped), &dropped_ran] { dropped_ran.fetch_add(1); }).has_value());
    app.stop();
    CHECK_EQ(finished.load(), 0);
    CHECK(code(app.bridge->on_worker([] {})) == ErrorCode::NotReady);
    gate.open();
    CHECK(eventually([&] { return finished.load() == 1 && dropped->load() == worker; }));
    CHECK_EQ(late.load(), static_cast<int>(LOGOS_ERR_NOT_READY));
    CHECK_EQ(dropped_ran.load(), 0);
    // The next start of the module has the same worker.
    CHECK(app.start().has_value());
    CHECK(worker_of(app) == worker);
}

// A route is released only once the call on it has returned, so the stop lasts as long as a blocking call does that is
// under way: one of the worker's, and one of any other thread of the app. The Runtime cancels such a call at the stop,
// and the stand-in here is a provider that does not react. A job that is not in a call holds nothing up.
TEST(host_bridge_stop_waits_for_a_blocking_call) {
    for (const bool on_the_worker : {true, false}) {
        Gate gate;
        Holding holding(gate, "call");
        std::atomic<int> answered{0};
        std::atomic<bool> stopped{false};
        App app;
        CHECK(app.start().has_value());
        CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
        if (on_the_worker) (void)worker_of(app);
        holding.on = true;
        const auto job = [&] { answered = app.bridge->client().read().has_value() ? 1 : 100; };
        std::thread other;
        if (on_the_worker) {
            CHECK(app.bridge->on_worker(job).has_value());
        } else {
            other = std::thread(job);
        }
        gate.wait_reached();
        std::thread stopping([&] {
            app.stop();
            stopped = true;
        });
        App::some_looks();
        CHECK(!stopped.load());
        gate.open();
        CHECK(eventually([&] { return stopped.load(); }));
        CHECK(eventually([&] { return answered.load() != 0; }));
        CHECK_EQ(answered.load(), 1);  // the call that ran keeps its answer
        stopping.join();
        if (other.joinable()) other.join();
    }
}

// So what these use has to live until the stop is over. After it none begins.
TEST(host_bridge_stop_waits_for_the_handler_that_runs) {
    for (const std::string_view of : {"on_state", "a client", "events()", "calls()"}) {
        Gate gate;
        std::atomic<int> begun{0}, over{0};
        std::atomic<bool> stopped{false};
        const auto held = [&] {
            begun.fetch_add(1);
            gate.hold();
            over.fetch_add(1);
        };
        App app;
        if (of == "on_state") app.also = [&](std::string_view, const host::BindingState&) { held(); };
        CHECK(app.start().has_value());
        if (of != "on_state") CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
        Result<Subscription> clients = Subscription();
        Result<host::Subscription> bridges = host::Subscription();
        Result<host::Call> call = host::Call();
        std::thread binding;
        if (of == "a client") {
            clients = app.bridge->client().subscribe_e([&](const Detail&) { held(); }, {}, 8);
            CHECK(clients.has_value());
            for (std::uint64_t i = 1; i <= 2; ++i) app.rc.handle(0).deliver(numbered(i));
        } else if (of == "events()") {
            bridges = app.bridge->subscribe([&](const Detail&) { held(); });
            CHECK(bridges.has_value());
            (void)worker_of(app);
            for (std::uint64_t i = 1; i <= 2; ++i) app.rc.handle(1).deliver(numbered(i));
        } else if (of == "calls()") {
            call = app.bridge->call([&](Result<Detail>) { held(); });
            CHECK(call.has_value());
            binding = std::thread([&] { (void)window_call(app, 0).answer(LOGOS_OK, an_answer()); });
        }
        gate.wait_reached();
        std::thread stopping([&] {
            app.stop();
            stopped = true;
        });
        App::some_looks();
        CHECK(!stopped.load());
        gate.open();
        stopping.join();
        CHECK_EQ(over.load(), 1);
        App::some_looks();
        CHECK_EQ(begun.load(), 1);
        if (binding.joinable()) binding.join();
    }
}

// What the clients themselves gave the app. Its end is an operation on the route's handle, so it waits for a blocking
// call there, which only the stop cancels. After the stop it asks the Runtime for nothing and waits for nothing.
TEST(host_bridge_what_the_clients_gave_goes_after_the_stop) {
    Gate gate, still;
    std::optional<Holding> holding(std::in_place, gate, "call");
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    const std::weak_ptr<detail::InstanceCore> core = app.module->core;
    std::optional<Client> client(app.bridge->client());
    const auto on = [&] {
        auto s = client->subscribe_e([](const Detail&) {}, {}, 8);
        CHECK(s.has_value());
        return s ? std::move(*s) : Subscription();
    };
    Subscription early = on(), late = on();
    auto call = client->prepare_read(5'000, [](Result<Detail>) {});
    CHECK(call.has_value() && call->submit().has_value());
    holding->on = true;
    std::thread user([&] { (void)app.bridge->client().read(); });
    gate.wait_reached();
    std::atomic<bool> ended{false};
    std::thread before([&] {
        early = {};
        ended = true;
    });
    App::some_looks();
    CHECK(!ended.load());
    gate.open();
    before.join();
    user.join();
    app.stop();
    holding.emplace(still);  // from now on whatever comes to the Runtime stands still
    holding->on = true;
    CHECK(window_does(still, [&] {
        late = {};
        call = PreparedCall();
        client.reset();
    }));
    CHECK(!core.expired());
    app.bridge.reset();
    CHECK(core.expired());
}

// A thread of the app's stands still inside `calls()` while others stop the module and destroy the bridge.
TEST(host_bridge_keeps_what_a_call_that_is_being_made_uses) {
    Gate gate;
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    const std::weak_ptr<detail::InstanceCore> core = app.module->core;
    std::atomic<bool> refused{false};
    std::thread user([&, part = app.bridge->part()] {
        const auto call = part->call<Client, Detail>(0, [](Result<Detail>) {}, [&](const auto& c, auto handler) {
            gate.hold();
            return c.prepare_read(5'000, std::move(handler));
        });
        refused = !call.has_value();
    });
    gate.wait_reached();
    app.stop();
    app.bridge.reset();
    CHECK(!core.expired());
    gate.open();
    user.join();
    CHECK(refused.load());
    CHECK(core.expired());
}

// An `events()` object holds the bridge's shared part, also past the bridge.
TEST(host_bridge_keeps_nothing_that_is_given_after_its_end) {
    auto of_the_app = std::make_shared<int>(0);
    const std::weak_ptr<int> held = of_the_app;
    const auto dropped = no_thread();
    App app;
    CHECK(app.start().has_value());
    (void)worker_of(app);
    const auto part = app.bridge->part();
    app.stop();
    app.bridge.reset();
    const auto sub = part->subscribe<Client>(0, [of_the_app](const Detail&) {}, {},
                                             [](const auto& c, auto handler, EndCallback end) {
                                                 return c.subscribe_e(std::move(handler), std::move(end), 8);
                                             });
    CHECK(!sub.has_value() && sub.error().code == ErrorCode::NotReady);
    CHECK(code(part->on_worker([t = Traced(dropped)] {})) == ErrorCode::NotReady);
    of_the_app.reset();
    CHECK(held.expired());
    CHECK(dropped->load() == std::this_thread::get_id());
}

TEST(host_bridge_job_may_wait_for_the_modules_stop) {
    std::atomic<bool> over{false};
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->on_worker([&] {
        app.stop();
        over = true;
    }).has_value());
    CHECK(eventually([&] { return over.load(); }));
    CHECK(!app.bridge->client().read().has_value());
}

TEST(host_bridge_subscription_may_be_ended_in_any_order_with_the_bridge) {
    std::atomic<int> ends{0};
    auto of_the_app = std::make_shared<int>(0);
    const std::weak_ptr<int> held = of_the_app;  // by the handlers
    host::Subscription old, last;
    App app;
    const auto on = [&] {
        auto s = app.bridge->subscribe([of_the_app](const Detail&) {}, [&](ErrorCode) { ends.fetch_add(1); });
        CHECK(s.has_value());
        return s ? std::move(*s) : host::Subscription();
    };
    CHECK(app.start().has_value());
    CHECK(app.tells(1));
    old = on();
    CHECK(eventually([&] { return app.rc.handle(1).subscriptions() == 1; }));
    app.stop();
    CHECK(app.start().has_value());
    CHECK(app.tells(2));
    last = on();
    CHECK(eventually([&] { return app.rc.handle(3).subscriptions() == 1; }));
    old.end();  // of the start before
    (void)worker_of(app);
    CHECK_EQ(app.rc.handle(3).subscriptions(), std::size_t{1});
    // The app's object goes while it still holds one, which ends with it; the rest is nothing.
    app.bridge.reset();
    CHECK_EQ(app.rc.handle(3).subscriptions(), std::size_t{0});
    of_the_app.reset();
    CHECK(held.expired());
    last.end();
    CHECK(!last);
    CHECK_EQ(ends.load(), 0);
}

TEST(host_bridge_end_waits_for_the_job_that_runs) {
    Gate gate;
    std::atomic<bool> finished{false};
    const auto dropped = no_thread();
    App app;
    CHECK(app.start().has_value());
    CHECK(app.bridge->on_worker([&] {
        gate.hold();
        App::some_looks();
        finished = true;
    }).has_value());
    gate.wait_reached();
    CHECK(app.bridge->on_worker([t = Traced(dropped)] {}).has_value());
    std::thread opener([&] {
        App::some_looks();
        gate.open();
    });
    app.bridge.reset();
    CHECK(finished.load());
    CHECK(dropped->load() != std::thread::id{} && dropped->load() != std::this_thread::get_id());
    opener.join();
}

// Every way into the module's binding, from threads of the app, while the Runtime stops and starts the module.
TEST(host_bridge_is_used_by_many_threads_while_its_module_stops) {
    std::atomic<bool> enough{false};
    std::atomic<int> read{0}, prepared{0}, subscribed{0}, worked{0}, called{0};
    App app;
    // The window's use asks for a route in the background, and every other use then waits for that answer. The Runtime
    // gives one always, and so does the stand-in here.
    std::atomic<bool> over{false};
    app.rc.answers = true;
    std::thread answering([&] {
        while (!over.load()) {
            app.rc.answer_submitted();
            std::this_thread::sleep_for(milliseconds(1));
        }
    });
    CHECK(app.start().has_value());
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    std::vector<std::thread> threads;
    const auto again = [&](std::function<void()> f) {
        threads.emplace_back([&, f = std::move(f)] {
            while (!enough.load()) {
                f();
                std::this_thread::sleep_for(milliseconds(1));
            }
        });
    };
    again([&] { read.fetch_add(app.bridge->client().read().has_value() ? 1 : 0); });
    again([&, kept = app.bridge->client()] { (void)kept.read(); });  // from before the first stop
    again([&] {
        auto p = app.bridge->client().prepare_read(5'000, [](Result<Detail>) {});
        if (p && p->submit()) prepared.fetch_add(1);
    });
    again([&] {
        const auto s = app.bridge->client().subscribe_e([](const Detail&) {}, {}, 8);
        subscribed.fetch_add(s.has_value() ? 1 : 0);
    });
    again([&] {
        const host::WindowThread mark;
        auto s = app.bridge->subscribe([](const Detail&) {});
        app.bridge->wake();
        (void)app.bridge->client().prepare_read(5'000, [](Result<Detail>) {});
        const auto call = app.bridge->call([](Result<Detail>) {});
        called.fetch_add(call.has_value() ? 1 : 0);
    });
    again([&] {
        (void)app.bridge->on_worker([&] { worked.fetch_add(app.bridge->client().read().has_value() ? 1 : 0); });
    });
    for (int i = 0; i < 12; ++i) {
        std::this_thread::sleep_for(milliseconds(10));
        app.stop();
        CHECK(app.start().has_value());
    }
    CHECK(eventually([&] { return read > 0 && prepared > 0 && subscribed > 0 && worked > 0 && called > 0; }));
    enough = true;
    for (std::thread& t : threads) t.join();
    app.stop();
    app.bridge.reset();
    over = true;
    answering.join();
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
