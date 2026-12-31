// tests/test_c5_lease_remote.cpp: a route lease over a binding that `connect_remote` gave (`RouteLease`,
// `RemoteRuntimeControl`; logos-sdk-common docs/ROUTE-LEASE.md R11, R12), over the mocks of `lease_mock.hpp`, in a
// shared and in a confined instance. Proves:
// - the lease ends with its admission: when the renewal and the open are both refused and the handle ended; never on a
//   clock, on two refusals alone, nor without an admission;
// - its consumer hears each carried subscription's end, then the lease's own, once, and every later use answers that code
//   and asks nothing of the Runtime;
// - `release` closes each lease's route by its name over the binding, tells, and only then gives the binding back;
//   `release_async` does the same in the background; a drop, and a `release` that cannot wait, do it without a callback.
#include "lease_mock.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace lease_mock;

constexpr std::array<std::uint8_t, 32> kNoRoot{};
// Endpoints of which a lease reads one thing: `admission` is there for Open Admission only. The mock reads none.
const std::vector<std::uint8_t> kEnrolled = {0xa0};
const std::vector<std::uint8_t> kAdmitted = {0xa1, 0x69, 'a', 'd', 'm', 'i', 's', 's', 'i', 'o', 'n', 0xa0};

// A consumer connected to `far`, with what it was told, in order.
struct Remote {
    const bool confined;
    const bool admission;
    std::atomic<std::uint64_t> now{kT0};
    std::atomic<std::uint64_t> mono{1};
    MockRc far;
    Confined c;
    Fixture f;
    std::mutex mu;
    std::vector<std::string> log;
    std::atomic<int> off_thread{0};
    std::function<void()> in_sub_end;  // in the subscription's end handler, before it says so
    std::optional<RemoteRuntimeControl> remote;
    std::optional<RouteLease> lease;
    std::optional<Subscription> sub;

    explicit Remote(bool in_confined, bool admitted = true) : confined(in_confined), admission(admitted) {
        far.clock = &now;
        for (MockRc* rc : {&c.rc, &f.rc}) rc->remote = &far;
        far.before_blocking = [this](std::string_view m) {
            if (m == "close_route") note("close_route");
        };
        far.before_release = [this] {
            note("released");
            std::lock_guard<std::mutex> lock(far.mu);
            for (MockHandle& h : far.handles) CHECK_EQ(h.released.load(), 1);
        };
        connect();
    }
    ~Remote() {
        run([this] { sub.reset(); });
        lease.reset();
        remote.reset();
    }
    RouteSet& routes() { return confined ? *c.routes : f.routes; }
    void connect() {
        auto r = routes().connect_remote(admission ? kAdmitted : kEnrolled, kNoRoot);
        CHECK(r.has_value());
        if (r) remote.emplace(std::move(*r));
    }
    // [ROUTE-LEASE R11] The Runtime ends the admission: the route is revoked, its handle ends, and a renewal and an open
    // are refused. The next use asks for both (`use(kBoth)`) and finds the end.
    void end_admission() {
        far.revoke("route-1");
        far.establish_code = LOGOS_ERR_NOT_AUTHORISED;
        far.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);
    }
    static constexpr int kBoth = 2;
    // Opens the lease, on this thread, which may block, and has it carry a subscription.
    void open(LeaseOptions o = {}) {
        o.clock = [this] { return now.load(); };
        o.monotonic = [this] { return mono.load() + (now.load() - kT0); };
        if (!o.on_end) o.on_end = [this](ErrorCode code) { say("lease ", code); };
        auto l = remote->route_set().lease(request(), std::move(o));
        CHECK(l.has_value());
        if (!l) return;
        CHECK(l->route().has_value());
        lease = std::move(*l);
        run([this] {
            auto s = ClientRoute(*lease).subscribe<Detail>("e", [this](const Detail&) { say("event ", ErrorCode::Ok); },
                                                           [this](ErrorCode code) {
                                                               if (in_sub_end) in_sub_end();
                                                               say("subscription ", code);
                                                           });
            CHECK(s.has_value());
            if (s) sub.emplace(std::move(*s));
        });
    }
    // On the module's thread in a confined instance, else here.
    template <class F>
    void run(F&& fn) {
        if (confined) {
            (void)c.core->module_thread->call_sync(std::forward<F>(fn));
        } else {
            fn();
        }
    }
    // One use where the module's code runs. In the background one its answer is completed first.
    Result<Route> use(int answers = 0) {
        Result<Route> out = unexpected(Failure(ErrorCode::Module));
        if (!confined) return lease->route();
        std::atomic<bool> done{false};
        const std::size_t first = far.prepared_count();
        run([&] {
            lease->route_async(std::nullopt, [&](Result<Route> r) {
                out = std::move(r);
                done = true;
            });
        });
        answer(first, answers);
        CHECK(eventually([&] { return done.load(); }));
        settle();
        return out;
    }
    void answer(std::size_t first, int answers) {
        for (int i = 0; i < answers; ++i) {
            const std::size_t at = first + static_cast<std::size_t>(i);
            if (!eventually([&] { return far.prepared_count() > at; })) break;
            std::thread([&] { far.complete(at); }).join();
        }
    }
    // The use that finds the admission's end, of a lease that an end callback closes: from then on it calls back no
    // more [ROUTE-LEASE R8], so a confined one is not answered.
    void find_the_end() {
        if (!confined) {
            CHECK(!lease->route().has_value());
            return;
        }
        const std::size_t first = far.prepared_count();
        run([&] { lease->route_async(std::nullopt, [](const Result<Route>& r) { CHECK(!r.has_value()); }); });
        answer(first, kBoth);
        settle();
    }
    void settle() {  // what is queued on the module's thread has run
        run([] {});
    }
    void say(const char* what, ErrorCode code) {
        if (confined && !c.is_module_thread()) off_thread.fetch_add(1);
        note(std::string(what) + std::to_string(static_cast<int>(code)));
    }
    void note(std::string what) {
        std::lock_guard<std::mutex> lock(mu);
        log.push_back(std::move(what));
    }
    std::vector<std::string> told() {
        std::lock_guard<std::mutex> lock(mu);
        return log;
    }
    int asked() { return far.renews.load() + far.establishes.load() + static_cast<int>(far.prepared_count()); }
};

std::string with(const char* what, ErrorCode code) { return what + std::to_string(static_cast<int>(code)); }
const std::string kSubDenied = with("subscription ", ErrorCode::NotAuthorised);
const std::string kLeaseDenied = with("lease ", ErrorCode::NotAuthorised);
const std::string kSubNotReady = with("subscription ", ErrorCode::NotReady);
const std::string kLeaseNotReady = with("lease ", ErrorCode::NotReady);
using Log = std::vector<std::string>;

// Standard error, meanwhile.
class CaughtStderr {
public:
    CaughtStderr() {
        std::fflush(stderr);
        dup2(fileno(file_), 2);
    }
    ~CaughtStderr() {
        std::fflush(stderr);
        dup2(saved_, 2);
        close(saved_);
        std::fclose(file_);
    }
    CaughtStderr(const CaughtStderr&) = delete;
    CaughtStderr& operator=(const CaughtStderr&) = delete;
    std::size_t lines_with(const std::string& what) {
        std::fflush(stderr);
        std::rewind(file_);
        std::size_t n = 0;
        char line[1024];
        while (std::fgets(line, sizeof line, file_) != nullptr) n += std::string(line).find(what) != std::string::npos;
        std::fseek(file_, 0, SEEK_END);
        return n;
    }

private:
    std::FILE* file_ = std::tmpfile();
    int saved_ = dup(2);
};

// --- The admission's end ----------------------------------------------------------------------------------

// The Runtimes refresh their decisions by themselves [SPEC INTERFACE l.3947]: no clock ends the lease.
TEST(lease_remote_goes_on_while_its_route_is_renewed) {
    for (const bool confined : {false, true}) {
        Remote r(confined);
        r.open();
        for (std::uint64_t n = 1; n <= 20; ++n) {
            r.now = kT0 + n * (kValidity - 1000);
            CHECK(r.use(1).has_value());
            CHECK(r.lease->expires_at() == std::optional<std::uint64_t>(kT0 + n * (kValidity - 1000) + kValidity));
        }
        CHECK_EQ(r.far.establishes.load(), 1);
        CHECK_EQ(r.far.handles.size(), 1u);
        CHECK(r.told().empty());
    }
}

TEST(lease_remote_end_is_told_once_and_asks_nothing_more) {
    for (const bool confined : {false, true}) {
        Remote r(confined);
        r.open();
        r.end_admission();
        auto over = r.use(Remote::kBoth);
        CHECK(!over.has_value() && over.error().code == ErrorCode::NotAuthorised);
        const int asked = r.asked();
        for (int i = 0; i < 3; ++i) {
            over = r.use();
            CHECK(!over.has_value() && over.error().code == ErrorCode::NotAuthorised);
        }
        CHECK((r.told() == Log{kSubDenied, kLeaseDenied}));
        CHECK_EQ(r.off_thread.load(), 0);
        r.run([&] {
            auto renew = r.lease->renew_if_due();
            CHECK(!renew.has_value() && renew.error().code == ErrorCode::NotAuthorised);
            renew = r.lease->renew_now();
            CHECK(!renew.has_value() && renew.error().code == ErrorCode::NotAuthorised);
            CHECK(!r.lease->left_ms().has_value());
            auto s = ClientRoute(*r.lease).subscribe<Detail>("e", [](const Detail&) {});
            CHECK(!s.has_value() && s.error().code == ErrorCode::NotAuthorised);
        });
        CHECK_EQ(r.asked(), asked);
        // Its route is still the Runtime's until the lease closes, or the binding is released.
        r.lease->close();
        CHECK_EQ(r.far.closes.load(), 1);
        CHECK((r.told() == Log{kSubDenied, kLeaseDenied, "close_route"}));
    }
}

// The lease's end waits for an end handler that runs already, of the subscription's own end.
TEST(lease_remote_end_comes_after_a_running_end_handler) {
    for (const bool confined : {false, true}) {
        Remote r(confined);
        std::atomic<bool> begun{false};
        r.in_sub_end = [&] {
            begun = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));  // longer than an end that does not wait takes
        };
        r.open();
        std::thread own([&] { r.far.handles.front().end_subscriptions(LOGOS_ERR_TIMEOUT); });
        CHECK(eventually([&] { return begun.load(); }));
        r.end_admission();
        CHECK(r.use(Remote::kBoth).error().code == ErrorCode::NotAuthorised);
        CHECK(eventually([&] { return r.told().size() >= 2u; }));
        own.join();
        CHECK(r.told() == (Log{with("subscription ", ErrorCode::Timeout), kLeaseDenied}));
    }
}

// [SPEC RUNTIME l.2850, l.3009] Both refused, and the handle's end reported.
TEST(lease_remote_ends_when_its_admission_is_refused) {
    for (const bool confined : {false, true}) {
        for (const bool admission : {true, false}) {
            Remote r(confined, admission);
            r.open();
            r.far.revoke("route-1");
            r.far.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);
            r.far.establish_code = LOGOS_ERR_NOT_AUTHORISED;
            auto over = r.use(2);
            CHECK(!over.has_value() && over.error().code == ErrorCode::NotAuthorised);
            if (admission) {
                CHECK((r.told() == Log{kSubDenied, kLeaseDenied}));
                const int asked = r.asked();
                CHECK(!r.use().has_value());
                CHECK_EQ(r.asked(), asked);
                continue;
            }
            // Under Mutual Runtime Enrollment there is no admission to end: the next use tries again.
            CHECK(r.told().empty());
            r.far.establish_code = LOGOS_OK;
            CHECK(r.use(1).has_value());
        }
    }
}

// The two refusals alone prove nothing: here the handle passed its end on the clock only, and no end was reported.
TEST(lease_remote_goes_on_after_two_refusals_alone) {
    Remote r(false);
    r.open();
    r.now = kT0 + kValidity + 1;
    r.far.establish_code = LOGOS_ERR_NOT_AUTHORISED;
    auto refused = r.use();
    CHECK(!refused.has_value() && refused.error().code == ErrorCode::NotAuthorised);
    CHECK(r.told().empty());
    r.far.establish_code = LOGOS_OK;
    CHECK(r.use().has_value());
    CHECK_EQ(r.lease->runtime_route_id(), std::string("route-2"));
}

// --- The release --------------------------------------------------------------------------------------------

TEST(lease_remote_release_closes_tells_and_gives_back) {
    for (const bool confined : {false, true}) {
        Remote r(confined);
        r.open();
        const int asked = r.asked();
        r.remote->release();
        CHECK((r.told() == Log{"close_route", kSubNotReady, kLeaseNotReady, "released"}));
        CHECK_EQ(r.off_thread.load(), 0);
        CHECK_EQ(r.far.binding_releases.load(), 1);
        auto after = r.use();
        CHECK(!after.has_value() && after.error().code == ErrorCode::NotReady);
        // No renewal failed, but whoever asks for the lease's state hears that it is over.
        const auto told = r.lease->renewal_failure();
        CHECK(told.has_value() && told->code == ErrorCode::NotReady);
        CHECK_EQ(r.asked(), asked);
        CHECK(!r.remote->route_set().lease(request()).has_value());
        r.lease->close();
        r.remote->release();
        r.remote.reset();
        CHECK_EQ(r.far.closes.load(), 1);
        CHECK_EQ(r.far.binding_releases.load(), 1);
    }
}

// On the module's thread, in the background, with every callback, and `on_released` last.
TEST(lease_remote_release_in_the_background) {
    for (const bool confined : {false, true}) {
        Remote r(confined);
        r.open();
        std::atomic<int> released{0};
        r.run([&] {
            r.remote->release_async([&] {
                r.say("done ", ErrorCode::Ok);
                released.fetch_add(1);
            });
            CHECK(!static_cast<bool>(*r.remote));
            auto now = r.lease->route();
            CHECK(!now.has_value());
        });
        CHECK(eventually([&] { return released.load() == 1; }));
        CHECK((r.told() == Log{"close_route", kSubNotReady, kLeaseNotReady, "released", "done 0"}));
        CHECK_EQ(r.off_thread.load(), 0);
        // One that asks later, too.
        r.run([&] { r.remote->release_async([&] { released.fetch_add(1); }); });
        CHECK(eventually([&] { return released.load() == 2; }));
        int empty = 0;
        RemoteRuntimeControl{}.release_async([&] { ++empty; });
        CHECK_EQ(empty, 1);
    }
}

// Dropped, or released where nobody can wait: the same work, and nobody is told, of an event neither. The second says so.
TEST(lease_remote_drop_is_silent) {
    for (const bool confined : {false, true}) {
        for (const bool drop : {true, false}) {
            Remote r(confined);
            r.open();
            std::atomic<int> route_ends{0};
            std::atomic<int> answers{0};
            auto plain = r.remote->route_set().open_route(request(), [&](ErrorCode) { route_ends.fetch_add(1); });
            CHECK(plain.has_value() && plain->routes.size() == 1u && plain->routes[0].route.has_value());
            auto call = plain->routes[0].route->prepare_raw("m", kEmptyMap, std::nullopt,
                                                            [&](const Result<std::vector<std::uint8_t>>&) { answers.fetch_add(1); });
            CHECK(call.has_value() && call->submit().has_value());
            CaughtStderr err;
            const auto let_go = [&] {
                r.far.handle(1).end(LOGOS_ERR_NOT_READY);  // queued, in a confined instance
                if (drop) {
                    r.remote.reset();
                } else {
                    r.remote->release();
                }
                r.far.handle(0).deliver(encode_unchecked(Detail{}));
            };
            if (drop && !confined) {
                let_go();
            } else if (confined) {
                r.run(let_go);
            } else {
                const NonBlockingThreadGuard ui;  // a GUI's main thread
                let_go();
            }
            CHECK(eventually([&] { return r.far.binding_releases.load() == 1; }));
            r.settle();
            const Log log = r.told();
            CHECK_EQ(r.far.closes.load(), 1);
            CHECK(!log.empty() && log.back() == "released");
            if (confined) {
                CHECK((log == Log{"close_route", "released"}));
                CHECK_EQ(route_ends.load(), 0);
            }
            CHECK_EQ(answers.load(), 0);
            CHECK_EQ(err.lines_with("use release_async"), drop ? 0u : 1u);
        }
    }
}

// Inside a callback of the binding's own lease it cannot wait either.
TEST(lease_remote_release_inside_its_own_callback) {
    for (const bool confined : {false, true}) {
        Remote r(confined);
        std::atomic<bool> hooked{false};
        LeaseOptions o;
        o.on_replaced = [&](const LeaseReplacement&) {
            r.remote->release();
            hooked = true;
        };
        r.open(std::move(o));
        r.far.replace_handles(true);
        CaughtStderr err;
        r.run([&] { (void)r.lease->renew_now(); });  // refused off the module's thread: over when it returns
        if (confined) std::thread([&] { r.far.complete(0); }).join();
        CHECK(eventually([&] { return r.far.binding_releases.load() == 1; }));
        CHECK(hooked.load());
        r.settle();
        CHECK((r.told() == Log{"close_route", "released"}));
        CHECK_EQ(err.lines_with("use release_async"), 1u);
    }
}

// The lease's end by the admission may do anything with the lease and the binding, as its end by a release may.
TEST(lease_remote_end_callbacks_may_close_and_release) {
    for (const bool confined : {false, true}) {
        for (const bool by_release : {false, true}) {
            for (const bool in_subscription : {true, false}) {
                Remote r(confined);
                std::atomic<int> done{0};
                const auto all = [&] {
                    r.lease->close();
                    r.remote->release_async([&] { done.fetch_add(1); });
                };
                LeaseOptions o;
                o.on_end = [&](ErrorCode code) {
                    r.say("lease ", code);
                    all();
                };
                r.open(std::move(o));
                if (in_subscription) {
                    r.run([&] {
                        auto s = ClientRoute(*r.lease).subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode) { all(); });
                        CHECK(s.has_value());
                        r.sub.reset();
                        if (s) r.sub.emplace(std::move(*s));
                    });
                }
                if (by_release) {
                    r.remote->release();
                } else {
                    r.end_admission();
                    r.find_the_end();
                    // The release waits for the answer to the lease's own `close_route`, a prepared call here.
                    if (confined) std::thread([&] { r.far.complete(Remote::kBoth); }).join();
                }
                CHECK(eventually([&] { return done.load() == 1; }));
                CHECK_EQ(r.far.binding_releases.load(), 1);
                CHECK_EQ(r.far.closes.load(), 1);
                // Closed by the first of them, the lease does not tell its own end any more.
                const Log log = r.told();
                CHECK_EQ(std::count_if(log.begin(), log.end(), [](const std::string& l) { return l.rfind("lease ", 0) == 0; }),
                         in_subscription ? 0 : 1);
            }
        }
    }
}

// [ROUTE-LEASE R11, R12] The release of the binding closes its route set, so it waits for an end that runs on another
// thread, of the subscription or of the lease, also when that one has closed the lease.
TEST(lease_remote_release_waits_for_an_end_callback) {
    for (const bool in_subscription : {true, false}) {
        for (const bool closes : {false, true}) {
            Remote r(false);
            std::atomic<bool> inside{false};
            std::atomic<bool> go{false};
            std::atomic<bool> released{false};
            const auto callback = [&] {
                if (closes) r.lease->close();
                inside = true;
                (void)eventually([&] { return go.load(); });
            };
            LeaseOptions o;
            o.on_end = [&](ErrorCode) {
                if (!in_subscription) callback();
            };
            r.open(std::move(o));
            if (in_subscription) r.in_sub_end = callback;
            r.end_admission();
            std::thread uses([&] { CHECK(!r.use().has_value()); });
            CHECK(eventually([&] { return inside.load(); }));
            std::thread releases([&] {
                r.remote->release();
                released = true;
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            CHECK(!released.load());
            CHECK_EQ(r.far.binding_releases.load(), 0);
            go = true;
            releases.join();
            uses.join();
            CHECK_EQ(r.far.binding_releases.load(), 1);
            CHECK_EQ(r.far.closes.load(), 1);
        }
    }
}

// A close in the first subscription's end stops the rest: the second one's end, and the lease's own.
// [ROUTE-LEASE R11] The handle's release is handed to the service thread there. However late that comes to it, the
// binding's release waits for it (`far.before_release` looks).
TEST(lease_remote_close_in_an_end_stops_the_rest) {
    for (const bool confined : {false, true}) {
        Remote r(confined);
        r.open();
        std::atomic<int> second{0};
        std::optional<Subscription> first, other;
        r.run([&] {
            r.sub.reset();
            auto a = ClientRoute(*r.lease).subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode code) {
                r.say("first ", code);
                LazyServiceThread& service = r.confined ? r.c.core->service_thread : r.f.svc;
                CHECK(service.post(Closure([] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); })));
                r.lease->close();
            });
            auto b = ClientRoute(*r.lease).subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode) { second.fetch_add(1); });
            CHECK(a.has_value() && b.has_value());
            if (a) first.emplace(std::move(*a));
            if (b) other.emplace(std::move(*b));
        });
        r.end_admission();
        r.find_the_end();
        CHECK_EQ(second.load(), 0);
        const Log log = r.told();
        CHECK(!log.empty() && log.front() == with("first ", ErrorCode::NotAuthorised));
        CHECK_EQ(std::count_if(log.begin(), log.end(), [](const std::string& l) { return l.rfind("lease ", 0) == 0; }), 0);
        if (confined) std::thread([&] { r.far.complete(Remote::kBoth); }).join();  // the lease's own `close_route`
        r.run([&] {
            first.reset();
            other.reset();
        });
    }
}

// An open that is on its way at the release is waited for, and its route is closed by its name before the binding goes.
TEST(lease_remote_release_waits_for_an_open) {
    Remote r(true);
    LeaseOptions o;
    o.clock = [&] { return r.now.load(); };
    auto lease = r.remote->route_set().lease(request(), std::move(o));
    CHECK(lease.has_value());
    r.run([&] { CHECK(!lease->route().has_value()); });
    CHECK_EQ(r.far.prepared_method(0), std::string("establish_route"));
    std::atomic<bool> returned{false};
    std::thread releases([&] {
        r.remote->release();
        returned = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!returned.load());
    CHECK_EQ(r.far.binding_releases.load(), 0);
    std::thread([&] { r.far.complete(0); }).join();
    releases.join();
    CHECK((r.told() == Log{"close_route", "released"}));
    CHECK_EQ(r.far.handle_count(), 0u);
}

// [ROUTE-LEASE R6, R11; G1417] The release has ended the lease, which holds its handle still, for a renewal that runs. A
// use then tries no refused resubscription, although the pause is over.
TEST(lease_remote_makes_no_try_once_it_is_over) {
    Remote r(false);
    std::atomic<bool> held{false};
    std::atomic<bool> go{true};
    r.far.before_blocking = [&](std::string_view m) {
        if (m == "close_route") r.note("close_route");
        if (m != "renew_route" || go.load()) return;
        held = true;
        (void)eventually([&] { return go.load(); });
    };
    r.open();
    g_subscribe_code = LOGOS_ERR_NOT_READY;
    r.far.handle(0).end(LOGOS_ERR_NOT_READY);
    CHECK(r.lease->renew_if_due().has_value());
    CHECK_EQ(r.far.handle_count(), 2u);
    const int asked = g_subscribes.load();
    go = false;
    std::thread renews([&] { (void)r.lease->renew_now(); });
    CHECK(eventually([&] { return held.load(); }));
    std::thread releases([&] { r.remote->release(); });
    CHECK(eventually([&] {
        const NonBlockingThreadGuard ui;
        return !r.lease->renew_if_due().has_value();
    }));
    CHECK_EQ(r.far.handle(1).released.load(), 0);
    CHECK_EQ(g_subscribes.load(), asked);
    r.now += 1000;
    CHECK(!r.lease->renew_if_due().has_value());
    CHECK_EQ(g_subscribes.load(), asked);
    go = true;
    renews.join();
    releases.join();
    g_subscribe_code = LOGOS_OK;
    CHECK((r.told() == Log{"close_route", kSubNotReady, kLeaseNotReady, "released"}));
}

// [ROUTE-LEASE R6, R11; G1417] Nor does one that the release has not come to yet. It refuses every use from its beginning,
// and waits here for a renewal in the lease made first, which it ends first.
TEST(lease_remote_makes_no_try_once_the_release_has_begun) {
    Remote r(false);
    LeaseOptions o;
    o.clock = [&r] { return r.now.load(); };
    o.monotonic = [&r] { return r.mono.load() + (r.now.load() - kT0); };
    auto first = r.remote->route_set().lease(request(), std::move(o));
    CHECK(first.has_value() && first->route().has_value());
    r.open();
    g_subscribe_code = LOGOS_ERR_NOT_READY;
    r.far.handle(1).end(LOGOS_ERR_NOT_READY);
    CHECK(r.lease->renew_if_due().has_value());
    CHECK_EQ(r.far.handle_count(), 3u);
    const int asked = g_subscribes.load();
    std::atomic<bool> held{false};
    std::atomic<bool> go{false};
    r.far.before_blocking = [&](std::string_view m) {
        if (m != "renew_route") return;
        held = true;
        (void)eventually([&] { return go.load(); });
    };
    std::thread renews([&] { (void)first->renew_now(); });
    CHECK(eventually([&] { return held.load(); }));
    std::thread releases([&] { r.remote->release(); });
    CHECK(eventually([&] { return !r.lease->renew_if_due().has_value(); }));
    r.now += 1000;
    const auto refused = r.lease->renew_if_due();
    CHECK(!refused.has_value() && refused.error().code == ErrorCode::NotReady);
    CHECK_EQ(g_subscribes.load(), asked);
    CHECK(r.told().empty());  // the lease is not over yet
    go = true;
    renews.join();
    releases.join();
    CHECK_EQ(g_subscribes.load(), asked);
    g_subscribe_code = LOGOS_OK;
    CHECK((r.told() == Log{kSubNotReady, kLeaseNotReady, "released"}));
}

// [ROUTE-LEASE R8, R11; G1417] A use on a thread that may not block tells a replacement, and leaves the try behind that
// to a thread that may wait. A release that has waited for this use tells the rest itself before it returns: the end of
// the subscription, and the lease's.
TEST(lease_remote_release_tells_what_a_use_has_left) {
    Remote r(false);
    std::function<void()> in_hook;
    LeaseOptions o;
    o.on_replaced = [&](const LeaseReplacement&) {
        if (in_hook) in_hook();
    };
    r.open(std::move(o));
    g_subscribe_code = LOGOS_ERR_NOT_READY;
    r.far.handle(0).end(LOGOS_ERR_NOT_READY);
    CHECK(r.lease->renew_if_due().has_value());
    CHECK_EQ(r.far.handle_count(), 2u);
    // The service thread is busy, so the next use tells a replacement that was made in a handler.
    std::atomic<bool> busy{false};
    std::atomic<bool> go{false};
    CHECK(r.f.svc.post([&] {
        busy = true;
        (void)eventually([&] { return go.load(); });
    }));
    CHECK(eventually([&] { return busy.load(); }));
    std::atomic<bool> replaced{false};
    auto h = r.lease->route();
    CHECK(h.has_value());
    g_subscribe_code = LOGOS_OK;
    auto own = h->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
        r.far.replace_handles(true);
        CHECK(r.lease->renew_now().has_value());
        r.far.replace_handles(false);
        replaced = true;
    });
    CHECK(own.has_value());
    g_subscribe_code = LOGOS_ERR_NOT_READY;
    r.far.handle(1).deliver(numbered(1));
    CHECK(eventually([&] { return replaced.load(); }));
    CHECK_EQ(r.far.handle_count(), 3u);
    r.now += 1000;  // the pause is over
    std::thread releases;
    in_hook = [&] {
        releases = std::thread([&] { r.remote->release(); });
        CHECK(eventually([&] { return r.far.handle(2).released.load() == 1; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // until it waits for this hook
    };
    {
        const NonBlockingThreadGuard ui;
        (void)r.lease->renew_if_due();
    }
    CHECK(releases.joinable());
    if (releases.joinable()) releases.join();
    CHECK((r.told() == Log{"close_route", kSubNotReady, kLeaseNotReady, "released"}));
    go = true;
    CHECK(drained(r.f.svc));
    g_subscribe_code = LOGOS_OK;
}

// [ROUTE-LEASE R11] The module's thread has ended, so nothing can be told any more. The release does not wait for that.
TEST(lease_remote_release_after_the_module_thread) {
    for (const bool same_id : {false, true}) {  // a later thread, which has the module thread's id
        Remote r(true);
        r.open();
        std::thread::id was{};
        r.run([&] { was = std::this_thread::get_id(); });
        r.c.core->module_thread->close();
        bool released = false;
        for (int tries = 0; same_id && !released && tries < 200; ++tries) {
            std::thread([&] {
                if (std::this_thread::get_id() != was) return;
                r.remote->release();
                released = true;
            }).join();
        }
        if (same_id && !released) std::printf("     race: no later thread got the module thread's id\n");
        if (!released) r.remote->release();
        CHECK((r.told() == Log{"close_route", "released"}));
    }
}

// [ROUTE-LEASE R11; G1409] A lease that another thread closes at that moment has its route closed by its name before
// the binding goes, wherever that thread is: at the end of the close, or with the answer to an open that was on its
// way. The release takes what that thread has not come to, so it does not wait for it, and may be made on that thread.
TEST(lease_remote_release_beside_a_close) {
    enum class Way { Close, LastCopy, Open };
    for (const Way way : {Way::Close, Way::LastCopy, Way::Open}) {
        for (const bool confined : {false, true}) {
            for (const bool nested : {false, true}) {
                Remote r(confined);
                const bool open = way == Way::Open;
                std::optional<RouteLease> late;
                if (open) {
                    LeaseOptions o;
                    o.clock = [&] { return r.now.load(); };
                    auto lease = r.remote->route_set().lease(request(), std::move(o));
                    CHECK(lease.has_value());
                    late.emplace(std::move(*lease));
                    r.far.before_blocking = [&, close = r.far.before_blocking](std::string_view m) {
                        close(m);
                        if (m == "establish_route") late->close();  // on its way at the close
                    };
                } else {
                    r.open();
                }
                if (way == Way::LastCopy) r.run([&] { r.sub.reset(); });
                const Pause pause(open ? "settled" : "closing", [&] {
                    if (nested) {
                        r.remote->release();
                    } else {
                        (void)eventually([&] { return r.far.binding_releases.load() == 1; });
                    }
                });
                std::thread closes([&] {
                    switch (way) {
                        case Way::Close: r.lease->close(); break;
                        case Way::LastCopy: r.lease.reset(); break;
                        case Way::Open: CHECK(!late->route().has_value()); break;
                    }
                });
                CHECK(eventually([&] { return pause.reached(); }));
                if (!nested) r.remote->release();
                closes.join();
                r.settle();
                CHECK((r.told() == Log{"close_route", "released"}));
                CHECK_EQ(r.far.closes.load(), 1);
                CHECK_EQ(r.far.binding_releases.load(), 1);
            }
        }
    }
}

// The same after a close on the module's thread, which waits for no answer. The release waits: for the answer of
// `close_route`, or for that of the open, whose route it then closes.
TEST(lease_remote_release_after_a_close) {
    for (const bool opening : {false, true}) {
        Remote r(true);
        if (opening) {
            LeaseOptions o;
            o.clock = [&] { return r.now.load(); };
            auto l = r.remote->route_set().lease(request(), std::move(o));
            CHECK(l.has_value());
            if (!l) continue;
            r.lease = std::move(*l);
            r.run([&] { CHECK(!r.lease->route().has_value()); });
        } else {
            r.open();
        }
        r.run([&] { r.lease->close(); });
        CHECK_EQ(r.far.prepared_of(opening ? "establish_route" : "close_route"), 1u);
        const std::size_t at = r.far.prepared_count() - 1;
        std::atomic<bool> released{false};
        std::thread releases([&] {
            r.remote->release();
            released = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK_EQ(r.far.binding_releases.load(), 0);
        const bool cancelled = r.far.prepared[at].released.load();
        CHECK(!cancelled);
        if (!cancelled) std::thread([&] { r.far.complete(at); }).join();
        const auto asked = [&] { return r.far.prepared_of("close_route") == 1u; };
        if (opening && !cancelled && eventually([&] { return released.load() || asked(); }) && asked()) {
            std::thread([&] { r.far.complete(at + 1); }).join();  // where the release did not close it itself
        }
        releases.join();
        CHECK_EQ(r.far.closes.load(), 1);
        const Log told = r.told();
        CHECK(!told.empty() && told.back() == "released");
    }
}

// [ROUTE-LEASE R11, IMPL] `connect_remote` waits for a release that is still in the background, or it would get the
// admission that the release is about to give up.
TEST(lease_remote_connect_waits_for_a_release) {
    Remote r(true);
    r.open();
    std::atomic<bool> go{false};
    r.far.before_release = [&] { (void)eventually([&] { return go.load(); }); };
    r.run([&] { r.remote->release_async(); });
    std::atomic<bool> connected{false};
    std::optional<RemoteRuntimeControl> again;
    std::thread connects([&] {
        auto next = r.routes().connect_remote(kAdmitted, kNoRoot);
        CHECK(next.has_value());
        CHECK_EQ(r.far.binding_releases.load(), 1);
        connected = true;
        if (next) again.emplace(std::move(*next));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(!connected.load());
    CHECK_EQ(r.c.rc.connects.load(), 1);
    go = true;
    connects.join();
    CHECK(static_cast<bool>(*again));
    r.far.before_release = {};
}

// Where a connect cannot wait, `on_released` is the place for it in a plain module: the release is over. In a confined
// one that is the module's thread, which must not connect.
TEST(lease_remote_connects_when_released) {
    for (const bool confined : {false, true}) {
        Remote r(confined);
        r.open();
        std::atomic<int> told{0};
        std::optional<RemoteRuntimeControl> again;
        r.run([&] {
            r.remote->release_async([&] {
                CHECK_EQ(r.far.binding_releases.load(), 1);
                const auto began = std::chrono::steady_clock::now();
                auto next = r.routes().connect_remote(kAdmitted, kNoRoot);
                CHECK(std::chrono::steady_clock::now() - began < kRemoteReleaseWait);
                CHECK_EQ(next.has_value(), !confined);
                if (next) {
                    again.emplace(std::move(*next));
                } else {
                    CHECK(next.error().code == ErrorCode::NotReady);
                }
                told.fetch_add(1);
            });
        });
        CHECK(eventually([&] { return told.load() == 1; }));
        CHECK_EQ(r.c.rc.connects.load() + r.f.rc.connects.load(), confined ? 1 : 2);
    }
}

}  // namespace
