// tests/test_c5_lease.cpp: the route lease (`RouteLease`; logos-sdk-common docs/ROUTE-LEASE.md, Basecamp step 12).
//
// Over the mocks of `lease_mock.hpp`. Proves:
// - R2: renewal ahead of expiry, at max(validity / 10, 5 s) left or less than the deadline, onto the same handle; the
//   answers of `renew_route`; a failed renewal keeps the handle, and a pause follows it; renewal on demand; no
//   `expires_at`, no renewal; the clocks are read at each use (R3).
// - R4: a new route, with a fresh request key, only when a refused renewal finds the handle gone.
// - R5: a replaced handle stays until its end, or past `kLeaseRetiredKept`, and never while a call is open on it.
// - R6: the hook moves a subscription to the new handle; inside it the lease hands out that handle, renewing nothing;
//   a carried subscription hears its own ends only, no event of it is lost to a slow handler, and none stays silent.
// - R7: `retry_is_safe`, and one retry, on another handle, only after NOT_AUTHORISED or NOT_READY.
// - R9: a typed client on a lease follows it. The lease closes with its route set, or with its last copy.
// What runs in the background (R8, R12) is `test_c5_lease_background.cpp`'s, a remote binding's lease (R11)
// `test_c5_lease_remote.cpp`'s, and what needs no Runtime Control `test_c5_lease_term.cpp`'s.
#include "lease_mock.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

// An event that never decodes. Its decoder waits for `go`.
struct Undecodable {
    static inline std::atomic<bool> inside{false};
    static inline std::atomic<bool> go{true};
};

}  // namespace

template <>
inline logos::sdk::Expected<Undecodable, logos::sdk::CodecError> logos::sdk::decode<Undecodable>(
    std::span<const std::uint8_t>, bool) {
    Undecodable::inside = true;
    (void)lease_mock::eventually([] { return Undecodable::go.load(); });
    return logos::sdk::unexpected(logos::sdk::CodecError{});
}

namespace {

using namespace lease_mock;

// --- R7 -------------------------------------------------------------------------------------------

TEST(lease_retry_is_safe_only_before_admission) {
    for (ErrorCode c : {ErrorCode::Ok, ErrorCode::MethodNotFound, ErrorCode::InvalidParams, ErrorCode::Module,
                        ErrorCode::Transport, ErrorCode::Timeout, ErrorCode::VersionMismatch, ErrorCode::Cancelled}) {
        CHECK(!retry_is_safe(c));
    }
    CHECK(retry_is_safe(ErrorCode::NotAuthorised));
    CHECK(retry_is_safe(ErrorCode::NotReady));
    static_assert(retry_is_safe(ErrorCode::NotReady), "a constant expression");
}

// --- R1: what a lease is made of --------------------------------------------------------------------

TEST(lease_is_one_route_with_a_schema) {
    Fixture f;
    RouteRequest all = request();
    all.cardinality = RouteCardinality::AllRuntimeVisible;
    auto a = f.routes.lease(all, f.options());
    CHECK(!a.has_value() && a.error().code == ErrorCode::InvalidParams);
    RouteRequest empty = request();
    empty.schema_cbor.clear();
    auto e = f.routes.lease(empty, f.options());
    CHECK(!e.has_value() && e.error().code == ErrorCode::InvalidParams);
    auto none = RouteSet{}.lease(request());
    CHECK(!none.has_value() && none.error().code == ErrorCode::NotReady);
    CHECK_EQ(f.rc.establishes.load(), 0);  // no Runtime Control call until a use
    auto l = f.routes.lease(request());
    CHECK(l.has_value());
    CHECK_EQ(f.rc.establishes.load(), 0);
    CHECK(!l->expires_at().has_value());
    CHECK(l->runtime_route_id().empty());
}

TEST(lease_opens_at_its_first_use_with_the_request_key) {
    Fixture f;
    RouteLease lease = f.lease("caller-key");
    auto r = lease.route();
    CHECK(r.has_value());
    CHECK_EQ(f.rc.establishes.load(), 1);
    CHECK_EQ(f.rc.key(0), std::string("caller-key"));
    CHECK_EQ(lease.runtime_route_id(), std::string("route-1"));
    CHECK(lease.expires_at() == std::optional<std::uint64_t>(kT0 + kValidity));
    CHECK_EQ(f.replacements(), 0u);  // the first open replaces nothing
}

// --- R2, R3 -----------------------------------------------------------------------------------------

TEST(lease_renews_ahead_of_expiry_and_keeps_the_handle) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    auto sub = h1->subscribe_raw("e", [](std::vector<std::uint8_t>) {});
    CHECK(sub.has_value());
    // A tenth of the validity left: not yet.
    f.now = kT0 + kValidity - kValidity / 10;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 0);
    // Less: due. The clock is read at this use: nothing renews from a timer.
    f.now = kT0 + kValidity - kValidity / 10 + 1;
    const std::uint64_t due = f.now.load();
    auto h2 = lease.route();
    // [SPEC RUNTIME l.3622] The renewal is the live handle's and its subscriptions'.
    CHECK(h2.has_value() && h2->route_id() == h1->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 1);
    CHECK_EQ(f.rc.handle_count(), 1u);
    CHECK_EQ(f.rc.handle(0).subscriptions(), 1u);
    CHECK_EQ(f.replacements(), 0u);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-1"));
    CHECK(lease.expires_at() == std::optional<std::uint64_t>(due + kValidity));
    CHECK(lease.left_ms() == std::optional<std::uint64_t>(kValidity));
    // Long after the first end the handle is the same.
    for (int i = 0; i < 20; ++i) {
        f.now = f.now.load() + kValidity - 1000;
        CHECK(lease.route().has_value());
    }
    CHECK_EQ(f.rc.renews.load(), 21);
    CHECK_EQ(f.rc.handle_count(), 1u);
    // A deadline longer than what is left renews first.
    const std::uint64_t t = f.now.load();
    f.now = t + 1000;
    CHECK(lease.route(kValidity - 1000).has_value());
    CHECK_EQ(f.rc.renews.load(), 21);
    CHECK(lease.route(kValidity - 999).has_value());
    CHECK_EQ(f.rc.renews.load(), 22);
}

// [ROUTE-LEASE R2; Fable F5] In the blocking form the use that ran a renewal, and each use that waited for it, gets the
// handle whatever it has left: no better one exists. Here a deadline longer than the validity.
TEST(lease_hands_the_renewed_handle_to_the_uses_that_waited) {
    Fixture f;
    RouteLease lease = f.lease();
    CHECK(lease.route().has_value());
    f.now = kT0 + kValidity - 1000;
    std::atomic<bool> in_renewal{false};
    std::atomic<bool> go{false};
    f.rc.before_blocking = [&](std::string_view m) {
        if (m != "renew_route") return;
        in_renewal = true;
        (void)eventually([&] { return go.load(); });
    };
    std::optional<Result<Route>> ran, waited;
    std::thread a([&] { ran = lease.route(kValidity * 2); });
    CHECK(eventually([&] { return in_renewal.load(); }));
    std::thread b([&] { waited = lease.route(kValidity * 2); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // b waits for a's renewal
    go = true;
    a.join();
    b.join();
    CHECK(ran.has_value() && ran->has_value());
    CHECK(waited.has_value() && waited->has_value() && ran.has_value() && ran->has_value() &&
          (*waited)->route_id() == (*ran)->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
}

TEST(lease_renewal_floor_is_five_seconds) {
    Fixture f(20'000);  // a tenth is 2 s: the 5 s floor decides
    RouteLease lease = f.lease();
    CHECK(lease.route().has_value());
    f.now = kT0 + 20'000 - 5'000;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 0);
    f.now = kT0 + 20'000 - 4'999;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 1);
}

TEST(lease_without_expires_at_never_renews) {
    Fixture f(0);
    RouteLease lease = f.lease();
    CHECK(lease.route().has_value());
    CHECK(!lease.expires_at().has_value());
    f.now = kT0 + 365ull * 24 * 3600 * 1000;
    CHECK(lease.route(1'000'000).has_value());
    CHECK(lease.renew_if_due().has_value());
    CHECK_EQ(f.rc.renews.load(), 0);
    CHECK_EQ(f.rc.establishes.load(), 1);
}

// [ROUTE-LEASE R2; G1402] It keeps the handle and pauses, a quarter of what is left. A use that the handle does not fit
// asks again in the pause.
TEST(lease_failed_renewal_keeps_the_handle) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    f.rc.renew_code = LOGOS_ERR_NOT_READY;
    f.now = kT0 + kValidity - 4000;
    auto kept = lease.route();
    CHECK(kept.has_value() && kept->route_id() == h1->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 1);  // a live handle: the refusal does not say that the route ended (R4)
    f.now = kT0 + kValidity - 3001;
    CHECK(lease.route().has_value() && lease.renew_if_due().has_value());
    CHECK_EQ(f.rc.renews.load(), 1);
    f.now = kT0 + kValidity - 3000;  // the pause is over
    auto r = lease.renew_if_due();
    CHECK(!r.has_value() && r.error().code == ErrorCode::NotReady);
    CHECK_EQ(f.rc.renews.load(), 2);
    // Not with less than the deadline left.
    auto late = lease.route(3001);
    CHECK(!late.has_value() && late.error().code == ErrorCode::NotReady);
    CHECK_EQ(f.rc.renews.load(), 3);
    CHECK(lease.expires_at() == std::optional<std::uint64_t>(kT0 + kValidity));
    f.rc.renew_code = LOGOS_OK;
    f.now = kT0 + kValidity - 2000;
    auto again = lease.route();
    CHECK(again.has_value() && again->route_id() == h1->route_id());
    CHECK(lease.expires_at() == std::optional<std::uint64_t>(kT0 + 2 * kValidity - 2000));
    CHECK_EQ(f.rc.handle_count(), 1u);
}

// [G1402] A renewal that succeeds and moves nothing, as where a grant ends the route, pauses too; and then the blocking
// form gives the handle with less than the deadline left, since another renewal gives no better one.
TEST(lease_pauses_after_a_renewal_that_moved_nothing) {
    Fixture f;
    RouteLease lease = f.lease();
    CHECK(lease.route().has_value());
    f.rc.renew_cfg.active = true;
    f.rc.renew_cfg.override_route_expires_at = std::optional<std::uint64_t>(kT0 + kValidity);
    f.now = kT0 + kValidity - 4000;
    for (int i = 0; i < 50; ++i) CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 1);
    auto r = lease.route(30'000);
    CHECK(r.has_value());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK(lease.left_ms() == std::optional<std::uint64_t>(4000u));
    f.now = kT0 + kValidity - 3000;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 2);
}

// A gain ends the pause, also one that `renew_now` made: the next renewal that is due comes at once.
TEST(lease_gain_ends_the_pause) {
    Fixture f;
    RouteLease lease = f.lease();
    CHECK(lease.route().has_value());
    f.rc.renew_cfg.active = true;
    f.rc.renew_cfg.override_route_expires_at = std::optional<std::uint64_t>(kT0 + kValidity);
    f.now = kT0 + 20'000;
    CHECK(lease.route(50'000).has_value());  // moves nothing: a pause of 10 s
    CHECK(lease.route(50'000).has_value());
    CHECK_EQ(f.rc.renews.load(), 1);
    f.rc.renew_cfg.active = false;
    CHECK(lease.renew_now().has_value());
    CHECK_EQ(f.rc.renews.load(), 2);
    f.now = kT0 + 28'000;
    CHECK(lease.route(55'000).has_value());
    CHECK_EQ(f.rc.renews.load(), 3);
    CHECK(lease.left_ms() == std::optional<std::uint64_t>(kValidity));
}

// [ROUTE-LEASE R3; G1401] The wall clock set back does not make the handle live longer: the monotonic one counts too.
TEST(lease_counts_on_two_clocks) {
    Fixture f;
    std::atomic<std::uint64_t> mono{5'000};
    LeaseOptions o = f.options();
    o.monotonic = [&] { return mono.load(); };
    auto l = f.routes.lease(request(), o);
    CHECK(l.has_value() && l->route().has_value());
    f.now = kT0 - 3'600'000u;
    mono = 5'000 + kValidity - 1000;
    CHECK(l->left_ms() == std::optional<std::uint64_t>(1000u));
    CHECK(l->route().has_value());
    CHECK_EQ(f.rc.renews.load(), 1);
}

// [ROUTE-LEASE R2; G1411]
TEST(lease_renews_on_demand) {
    Fixture f;
    RouteLease lease = f.lease();
    CHECK(!lease.left_ms().has_value());
    CHECK(lease.renew_now().has_value());  // nothing is open yet: it opens
    CHECK_EQ(f.rc.establishes.load(), 1);
    CHECK_EQ(f.rc.renews.load(), 0);
    f.now = kT0 + 1000;
    CHECK(lease.renew_now().has_value());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK(lease.left_ms() == std::optional<std::uint64_t>(kValidity));
    CHECK(lease.renew_now().has_value());  // gains nothing: a success all the same
    CHECK_EQ(f.rc.renews.load(), 2);
    // Its failure, and no pause after it: the renewal that is due comes at once.
    f.now = f.now.load() + kValidity - 4000;
    f.rc.renew_code = LOGOS_ERR_NOT_READY;
    auto r = lease.renew_now();
    CHECK(!r.has_value() && r.error().code == ErrorCode::NotReady);
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 4);
    // In the pause after that one, on demand asks again.
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 4);
    CHECK(!lease.renew_now().has_value());
    CHECK_EQ(f.rc.renews.load(), 5);
    CHECK_EQ(f.rc.handle_count(), 1u);
    // Off a confined thread the asynchronous form calls back before it returns.
    f.rc.renew_code = LOGOS_OK;
    int called = 0;
    lease.renew_now_async([&](Result<void> done) { called += done.has_value() ? 1 : 100; });
    CHECK_EQ(called, 1);
    lease.close();
    auto closed = lease.renew_now();
    CHECK(!closed.has_value() && closed.error().code == ErrorCode::NotReady);
    CHECK(!lease.left_ms().has_value());
    CHECK(!RouteLease{}.renew_now().has_value() && !RouteLease{}.left_ms().has_value());
}

// --- R4 -------------------------------------------------------------------------------------------

TEST(lease_reopens_after_the_handle_ended) {
    Fixture f;
    RouteLease lease = f.lease("caller-key");
    auto h1 = lease.route();
    CHECK(h1.has_value());
    f.rc.revoke("route-1");
    f.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);  // the route's end, reported
    auto h2 = lease.route();
    CHECK(h2.has_value() && h2->route_id() != h1->route_id());
    // The handle's end alone does not say the route ended: one renewal, refused, then the open.
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 2);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-2"));
    // [SPEC RUNTIME l.3074-3082] Not the first key: that one would replay the ended route.
    CHECK(f.rc.key(1) != f.rc.key(0));
    CHECK(f.rc.key(1).rfind("sdk-req-", 0) == 0);
    CHECK_EQ(f.replacements(), 1u);
    CHECK(f.replacements() == 1u && f.replaced[0].reopened);
    // Once a renewal said the route ended, a use opens without one; with a fresh key too.
    f.rc.revoke("route-2");
    f.rc.handle(1).end(LOGOS_ERR_NOT_AUTHORISED);
    f.rc.establish_code = LOGOS_ERR_NOT_AUTHORISED;
    auto refused = lease.route();
    CHECK(!refused.has_value() && refused.error().code == ErrorCode::NotAuthorised);
    CHECK_EQ(f.rc.renews.load(), 2);
    f.rc.establish_code = LOGOS_OK;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 2);
    CHECK_EQ(f.rc.establishes.load(), 4);
    CHECK(f.rc.key(3) != f.rc.key(0));
}

// [SPEC INTERFACE l.1443, l.1456; RUNTIME l.3335, l.3338] A handle that ended with TRANSPORT_ERROR lost its invocation
// path, not its route: the renewal makes a replacement handle for the same route.
TEST(lease_renews_after_a_handle_ended_with_transport_error) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    f.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
    auto h2 = lease.route();
    CHECK(h2.has_value() && h2->route_id() != h1->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 1);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-1"));
    CHECK(lease.expires_at() == std::optional<std::uint64_t>(kT0 + kValidity));
    CHECK_EQ(f.replacements(), 1u);
    CHECK(f.replacements() == 1u && !f.replaced[0].reopened);
    // A refusal that does not say the route ended keeps the lease on it: the next use renews again.
    f.rc.handle(1).end(LOGOS_ERR_TRANSPORT);
    f.rc.renew_code = LOGOS_ERR_TRANSPORT;
    auto refused = lease.route();
    CHECK(!refused.has_value() && refused.error().code == ErrorCode::Transport);
    CHECK_EQ(f.rc.establishes.load(), 1);
    f.rc.renew_code = LOGOS_OK;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 3);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-1"));
}

// [SPEC RUNTIME l.3094, l.1261-1262] A route closed outside the lease: its handle ends with NOT_READY, and so is its
// renewal refused. That NOT_READY after the handle's end says the route ended: the lease opens a new one. (Before the
// end, a NOT_READY renewal keeps the handle: `lease_failed_renewal_keeps_the_handle`.)
TEST(lease_reopens_when_a_renewal_after_the_end_is_not_ready) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    f.rc.close("route-1");
    f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
    auto h2 = lease.route();
    CHECK(h2.has_value() && h2->route_id() != h1->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 2);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-2"));
    CHECK(f.replacements() == 1u && f.replaced[0].reopened);
}

// [ROUTE-LEASE R4] Only the Runtime can say that the route is over. A renewal that this SDK refused itself, here as when
// the instance stops, asked nobody: the next use renews the same route.
TEST(lease_own_refusal_of_a_renewal_does_not_end_the_route) {
    Confined c;
    LeaseOptions o;
    o.clock = [&c] { return c.now.load(); };
    auto lease = c.routes->lease(request({}), std::move(o));
    CHECK(lease.has_value());
    if (!lease) return;
    CHECK(lease->route().has_value());
    c.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
    CHECK(eventually([&] { return !lease->left_ms().has_value(); }));
    const auto stopping = [&](bool on) {
        std::lock_guard<std::mutex> lock(c.core->uses_mu);
        c.core->bindings_ended = on;
    };
    stopping(true);
    const auto refused = lease->route();
    CHECK(!refused.has_value() && refused.error().code == ErrorCode::NotReady);
    CHECK_EQ(c.rc.renews.load(), 0);
    stopping(false);
    c.now += 1'000;
    CHECK(lease->route().has_value());
    CHECK_EQ(c.rc.renews.load(), 1);
    CHECK_EQ(c.rc.establishes.load(), 1);
    CHECK_EQ(lease->runtime_route_id(), std::string("route-1"));
}

TEST(lease_reopens_when_a_late_renewal_is_refused) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    // Past the end, which was not reported: the renewal is refused with NOT_AUTHORISED (RUNTIME l.3094).
    f.now = kT0 + kValidity + 1;
    auto h2 = lease.route();
    CHECK(h2.has_value() && h2->route_id() != h1->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 2);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-2"));
    CHECK(lease.expires_at() == std::optional<std::uint64_t>(kT0 + kValidity + 1 + kValidity));
    CHECK(f.replaced.size() == 1u && f.replaced[0].reopened);
    // A refused open is the use's failure; the next use tries again.
    f.rc.revoke("route-2");
    f.rc.handle(1).end(LOGOS_ERR_NOT_AUTHORISED);
    f.rc.establish_code = LOGOS_ERR_NOT_AUTHORISED;
    auto refused = lease.route();
    CHECK(!refused.has_value() && refused.error().code == ErrorCode::NotAuthorised);
    f.rc.establish_code = LOGOS_OK;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.establishes.load(), 4);
}

// --- R5 -------------------------------------------------------------------------------------------

TEST(lease_keeps_a_replaced_handle_until_its_end) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    // A prepared call open on the first handle.
    auto call = h1->prepare_raw("m", kEmptyMap, std::nullopt, [](Result<std::vector<std::uint8_t>>) {});
    CHECK(call.has_value());
    f.replace_handle(lease);
    CHECK_EQ(f.rc.handle_count(), 2u);
    CHECK_EQ(f.replacements(), 1u);
    CHECK(f.replacements() == 1u && f.replaced[0].old_route.route_id() == h1->route_id() && !f.replaced[0].reopened);
    // [SPEC RUNTIME l.3338] The old handle stays: its session ends at its own expiry.
    CHECK_EQ(f.rc.handle(0).released.load(), 0);
    CHECK(h1->call_raw("m", kEmptyMap).has_value());
    f.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);  // its session's end
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.handle(0).released.load(), 0);  // the call is open
    call->release();
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.handle(0).released.load(), 1);
    // Past `kLeaseRetiredKept` replaced handles that have not ended, the oldest goes.
    for (std::size_t i = 0; i < kLeaseRetiredKept + 2; ++i) f.replace_handle(lease);
    CHECK_EQ(f.rc.handle_count(), kLeaseRetiredKept + 4);
    CHECK_EQ(f.rc.handle(1).released.load(), 1);
    CHECK_EQ(f.rc.handle(2).released.load(), 1);
    CHECK_EQ(f.rc.handle(3).released.load(), 0);
    // One with a call open is not cancelled: the oldest without one goes.
    auto h4 = f.replaced[3].old_route;
    auto open = h4.prepare_raw("m", kEmptyMap, std::nullopt, [](Result<std::vector<std::uint8_t>>) {});
    CHECK(open.has_value());
    f.replace_handle(lease);
    CHECK_EQ(f.rc.handle(3).released.load(), 0);
    CHECK_EQ(f.rc.handle(4).released.load(), 1);
}

// --- R6 -------------------------------------------------------------------------------------------

TEST(lease_hook_moves_a_subscription_to_the_new_handle) {
    Fixture f;
    std::shared_ptr<RouteLease> self = std::make_shared<RouteLease>();
    std::shared_ptr<Subscription> sub = std::make_shared<Subscription>();
    std::vector<std::uint64_t> olds;
    std::thread::id hook_thread;
    int renews_in_hook = -1;
    bool new_handle_in_hook = false;
    auto l = f.routes.lease(request(), f.options([&](const LeaseReplacement& r) {
        hook_thread = std::this_thread::get_id();
        olds.push_back(r.old_route.route_id());
        // Subscribe on the new handle, then end the old subscription.
        auto next = r.new_route.subscribe_raw("e", [](std::vector<std::uint8_t>) {});
        CHECK(next.has_value());
        (void)sub->unsubscribe();
        *sub = std::move(*next);
        // Inside the hook the lease hands out the new handle and renews nothing, though the deadline is past the
        // route's end. (Once: a hook that renewed would replace the handle again, and run again, for ever.)
        if (olds.size() == 1) {
            const int before = f.rc.renews.load();
            auto in = self->route(kValidity * 10);
            new_handle_in_hook = in.has_value() && in->route_id() == r.new_route.route_id();
            renews_in_hook = f.rc.renews.load() - before;
        }
    }));
    CHECK(l.has_value());
    *self = *l;
    auto h1 = l->route();
    CHECK(h1.has_value());
    auto first = h1->subscribe_raw("e", [](std::vector<std::uint8_t>) {});
    CHECK(first.has_value());
    *sub = std::move(*first);
    CHECK_EQ(f.rc.handle(0).subscriptions(), 1u);
    f.replace_handle(*l);
    CHECK_EQ(f.rc.renews.load(), 2);
    CHECK(hook_thread == std::this_thread::get_id());
    CHECK_EQ(f.rc.handle(0).subscriptions(), 0u);
    CHECK_EQ(f.rc.handle(1).subscriptions(), 1u);
    CHECK(new_handle_in_hook);
    CHECK_EQ(renews_in_hook, 0);
    // One hook per replacement, in their order.
    f.replace_handle(*l);
    CHECK_EQ(olds.size(), 2u);
    CHECK(olds.size() == 2u && olds[0] == h1->route_id());
    CHECK_EQ(f.rc.handle(2).subscriptions(), 1u);
    (void)sub->unsubscribe();
    self.reset();
}

// [ROUTE-LEASE R6; Fable F7] The hook never runs under the lease's lock: while it runs, another thread's use of the
// lease returns. (Under the lock that use would wait until the hook ended; the hook waits for it only a while.)
TEST(lease_hook_runs_outside_the_lease_lock) {
    Fixture f;
    std::shared_ptr<RouteLease> self = std::make_shared<RouteLease>();
    std::optional<std::thread> other;
    std::atomic<bool> other_done{false};
    std::atomic<int> returned_in_hook{-1};
    auto l = f.routes.lease(request(), f.options([&](const LeaseReplacement&) {
        other.emplace([&] {
            (void)self->route();
            other_done = true;
        });
        returned_in_hook = eventually([&] { return other_done.load(); }) ? 1 : 0;
    }));
    CHECK(l.has_value());
    *self = *l;
    CHECK(l->route().has_value());
    f.replace_handle(*l);  // the hook runs
    if (other) other->join();
    CHECK_EQ(returned_in_hook.load(), 1);
    self.reset();
}

// [ROUTE-LEASE R6; Fable F6] A subscription made through a lease client is the lease's to carry: at each replacement,
// before the hook, it is made on the new handle, then its part on the old one ends. The consumer holds one object.
TEST(lease_carries_a_subscription_made_through_it) {
    Fixture f;
    std::size_t on_new_in_hook = 99;
    auto l = f.routes.lease(request(), f.options([&](const LeaseReplacement&) {
        on_new_in_hook = f.rc.handle(f.rc.handle_count() - 1).subscriptions();
    }));
    CHECK(l.has_value());
    ClientRoute client(*l);
    std::atomic<int> ends{0};
    auto sub = client.subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode) { ends.fetch_add(1); });
    CHECK(sub.has_value());
    CHECK_EQ(f.rc.handle(0).subscriptions(), 1u);
    f.now = kT0 + kValidity - 1000;
    CHECK(l->renew_if_due().has_value());  // the same handle: it stays where it is
    CHECK_EQ(f.rc.handle(0).subscriptions(), 1u);
    f.replace_handle(*l);
    CHECK_EQ(on_new_in_hook, 1u);  // the hook found it on the new handle
    CHECK_EQ(f.rc.handle(0).subscriptions(), 0u);
    CHECK_EQ(f.rc.handle(1).subscriptions(), 1u);
    CHECK(sub.has_value() && static_cast<bool>(*sub));
    // A handle's end is not the subscription's; a re-open carries it too.
    f.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);
    f.rc.revoke("route-1");
    f.rc.handle(1).end(LOGOS_ERR_NOT_AUTHORISED);
    CHECK(l->route().has_value());
    CHECK_EQ(l->runtime_route_id(), std::string("route-2"));
    CHECK_EQ(f.rc.handle(2).subscriptions(), 1u);
    // A refusal that a later handle may not repeat: the old part stays, and the next replacement tries at once.
    g_subscribe_code = LOGOS_ERR_NOT_READY;
    f.replace_handle(*l);
    g_subscribe_code = LOGOS_OK;
    CHECK_EQ(f.rc.handle(2).subscriptions(), 1u);
    CHECK_EQ(f.rc.handle(3).subscriptions(), 0u);
    f.replace_handle(*l);
    CHECK_EQ(f.rc.handle(2).subscriptions(), 0u);
    CHECK_EQ(f.rc.handle(4).subscriptions(), 1u);
    CHECK_EQ(ends.load(), 0);
    // The consumer's unsubscribe ends it for good.
    CHECK(sub.has_value() && sub->unsubscribe().has_value());
    CHECK_EQ(f.rc.handle(4).subscriptions(), 0u);
    f.replace_handle(*l);
    CHECK_EQ(f.rc.handle(5).subscriptions(), 0u);
    CHECK_EQ(ends.load(), 0);
}

// [ROUTE-LEASE R6; G1417] A handle ends, and the new one, which then lives, refuses its subscription for a while. No
// replacement comes, so the uses of the lease try again: after 1 s, then twice as long each time.
struct Refused {
    Fixture f;
    RouteLease lease = f.lease();
    ClientRoute client{lease};
    std::atomic<int> heard{0};
    std::atomic<int> ends{0};
    std::atomic<int> code{0};
    Result<Subscription> sub = client.subscribe<Detail>("e", [this](const Detail&) { heard.fetch_add(1); },
                                                        [this](ErrorCode c) {
                                                            code = static_cast<int>(c);
                                                            ends.fetch_add(1);
                                                        });
    int asked = g_subscribes.load();

    explicit Refused(logos_error_code_t with) {
        CHECK(sub.has_value());
        g_subscribe_code = with;
    }
    ~Refused() { g_subscribe_code = LOGOS_OK; }
    int tries() const { return g_subscribes.load() - asked; }
    // The tries once `ms` more have passed, with a tick at least every second.
    int after(std::uint64_t ms) {
        for (std::uint64_t left = ms;;) {
            const std::uint64_t step = std::min<std::uint64_t>(left, 1000);
            f.now += step;
            CHECK(lease.renew_if_due().has_value());
            left -= step;
            if (left == 0) return tries();
        }
    }
};

TEST(lease_carry_tries_again_on_a_handle_that_stays) {
    Refused r(LOGOS_ERR_NOT_READY);
    r.f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
    CHECK_EQ(r.after(0), 1);
    CHECK_EQ(r.f.rc.handle_count(), 2u);
    CHECK_EQ(r.after(999), 1);
    CHECK_EQ(r.after(1), 2);
    CHECK_EQ(r.after(1999), 2);
    CHECK_EQ(r.after(1), 3);
    CHECK_EQ(r.f.rc.handle(0).released.load(), 1);  // and its part there is over
    g_subscribe_code = LOGOS_OK;
    r.f.now += 4000;
    CHECK(r.lease.route().has_value());  // any use does it
    CHECK_EQ(r.tries(), 4);
    CHECK_EQ(r.f.rc.handle(1).subscriptions(), 1u);
    r.f.rc.handle(1).deliver(encode_unchecked(Detail{}));
    CHECK(eventually([&] { return r.heard.load() == 1; }));
    for (int i = 0; i < 100; ++i) CHECK_EQ(r.after(1000), 4);
    CHECK_EQ(r.f.rc.handle_count(), 2u);
    CHECK_EQ(r.ends.load(), 0);
    // The next time begins with the short pause again, and with the count.
    g_subscribe_code = LOGOS_ERR_TRANSPORT;
    r.f.rc.handle(1).end(LOGOS_ERR_TRANSPORT);
    CHECK_EQ(r.after(0), 5);
    CHECK_EQ(r.after(1000), 6);  // the fifth refusal, but only the second in a row
    // A replacement does not wait for the pause, though the handle that the subscription was on is gone.
    g_subscribe_code = LOGOS_OK;
    r.f.replace_handle(r.lease);
    CHECK_EQ(r.tries(), 7);
    CHECK_EQ(r.f.rc.handle(3).subscriptions(), 1u);
    r.f.rc.handle(3).deliver(encode_unchecked(Detail{}));
    CHECK(eventually([&] { return r.heard.load() == 2; }));
    CHECK_EQ(r.ends.load(), 0);
}

// A refusal that stays: the fifth in a row, 15 s after the first, ends the subscription, with its own code, once.
TEST(lease_carry_tells_a_refusal_that_stays) {
    const std::vector<logos_error_code_t> codes{LOGOS_ERR_NOT_AUTHORISED, LOGOS_ERR_NOT_READY, LOGOS_ERR_TRANSPORT};
    for (std::size_t i = 0; i < codes.size(); ++i) {
        const logos_error_code_t last = codes[(i + 1) % codes.size()];
        Refused r(codes[i]);
        r.f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
        int tries = r.after(0);
        for (const std::uint64_t pause : {1000u, 2000u, 4000u}) CHECK_EQ(r.after(pause), ++tries);
        CHECK_EQ(r.after(7999), 4);
        CHECK_EQ(r.ends.load(), 0);
        g_subscribe_code = last;
        CHECK_EQ(r.after(1), 5);
        CHECK(eventually([&] { return r.ends.load() == 1; }));
        CHECK_EQ(r.code.load(), static_cast<int>(last));
        for (int k = 0; k < 100; ++k) CHECK_EQ(r.after(1000), 5);
        g_subscribe_code = LOGOS_OK;
        r.f.replace_handle(r.lease);
        CHECK_EQ(r.tries(), 5);
        CHECK_EQ(r.ends.load(), 1);
        // The consumer subscribes again.
        CHECK(r.client.subscribe<Detail>("e", [](const Detail&) {}).has_value());
    }
}

// A handle that a call keeps is not released, though its end was reported. Nothing comes from it any more all the same.
TEST(lease_carry_ends_beside_a_handle_that_ended_and_is_kept) {
    Refused r(LOGOS_ERR_NOT_READY);
    auto h = r.lease.route();
    CHECK(h.has_value());
    auto call = h->prepare_raw("m", kEmptyMap, std::nullopt, [](Result<std::vector<std::uint8_t>>) {});
    CHECK(call.has_value());
    r.f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
    int tries = 0;
    for (const std::uint64_t pause : {0u, 1000u, 2000u, 4000u}) CHECK_EQ(r.after(pause), ++tries);
    CHECK_EQ(r.ends.load(), 0);
    CHECK_EQ(r.after(8000), 5);
    CHECK_EQ(r.f.rc.handle(0).released.load(), 0);
    CHECK(eventually([&] { return r.ends.load() == 1; }));
    CHECK_EQ(r.code.load(), static_cast<int>(ErrorCode::NotReady));
    call->release();
}

// How soon it is told depends on the uses: with one every 10 s the fifth refusal comes after 40 s.
TEST(lease_carry_counts_five_refusals_however_long_they_take) {
    Refused r(LOGOS_ERR_NOT_READY);
    r.f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
    CHECK_EQ(r.after(0), 1);
    for (int i = 2; i <= 5; ++i) {
        CHECK_EQ(r.ends.load(), 0);
        r.f.now += 10'000;
        CHECK(r.lease.renew_if_due().has_value());
        CHECK_EQ(r.tries(), i);
    }
    CHECK(eventually([&] { return r.ends.load() == 1; }));
}

// Replacements that follow each other at once are tries too. They end nothing before the 15 s are over, though the old
// handle is gone; then the next refusal does.
TEST(lease_carry_counts_no_five_replacements_in_a_moment) {
    for (const bool at_a_use : {true, false}) {
        Refused r(LOGOS_ERR_NOT_READY);
        r.f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
        CHECK_EQ(r.after(0), 1);
        for (int i = 2; i <= 6; ++i) {
            r.f.now += 100;
            r.f.replace_handle(r.lease);
            CHECK_EQ(r.tries(), i);
        }
        CHECK_EQ(r.f.rc.handle(0).released.load(), 1);
        CHECK_EQ(r.ends.load(), 0);
        if (at_a_use) {
            CHECK_EQ(r.after(29'999), 6);  // each of the six doubled the pause
            CHECK_EQ(r.ends.load(), 0);
            CHECK_EQ(r.after(1), 7);
        } else {
            r.f.now += 14'499;
            r.f.replace_handle(r.lease);
            CHECK_EQ(r.tries(), 7);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            CHECK_EQ(r.ends.load(), 0);
            r.f.now += 1;
            r.f.replace_handle(r.lease);
            CHECK_EQ(r.tries(), 8);
        }
        CHECK(eventually([&] { return r.ends.load() == 1; }));
        CHECK_EQ(r.code.load(), static_cast<int>(ErrorCode::NotReady));
    }
}

// One try is for all that wait, and the pause is the lease's: nine refusals in one try double it once.
TEST(lease_carry_makes_one_try_for_all) {
    Refused r(LOGOS_OK);
    std::vector<Subscription> more;
    for (int i = 0; i < 8; ++i) {
        auto sub = r.client.subscribe<Detail>("e", [&](const Detail&) { r.heard.fetch_add(1); },
                                              [&](ErrorCode) { r.ends.fetch_add(1); });
        CHECK(sub.has_value());
        if (sub) more.push_back(std::move(*sub));
    }
    r.asked = g_subscribes.load();
    g_subscribe_code = LOGOS_ERR_NOT_READY;
    r.f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
    CHECK_EQ(r.after(0), 9);
    CHECK_EQ(r.after(999), 9);
    CHECK_EQ(r.after(1), 18);
    CHECK_EQ(r.after(1999), 18);
    CHECK_EQ(r.after(1), 27);
    g_subscribe_code = LOGOS_OK;
    CHECK_EQ(r.after(3999), 27);
    CHECK_EQ(r.after(1), 36);
    CHECK_EQ(r.f.rc.handle(1).subscriptions(), 9u);
    r.f.rc.handle(1).deliver(encode_unchecked(Detail{}));
    CHECK(eventually([&] { return r.heard.load() == 9; }));
    CHECK_EQ(r.ends.load(), 0);
}

// A refused open makes no handle, so no try: nothing is counted while there is none.
TEST(lease_carry_counts_nothing_without_a_handle) {
    Refused r(LOGOS_ERR_NOT_READY);
    r.f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
    CHECK_EQ(r.after(0), 1);
    r.f.rc.renew_code = LOGOS_ERR_NOT_READY;
    r.f.rc.establish_code = LOGOS_ERR_NOT_READY;
    r.f.rc.handle(1).end(LOGOS_ERR_NOT_READY);
    for (int i = 0; i < 100; ++i) {
        r.f.now += 1000;
        CHECK(!r.lease.renew_if_due().has_value());
    }
    CHECK_EQ(r.tries(), 1);
    CHECK_EQ(r.ends.load(), 0);
    r.f.rc.renew_code = LOGOS_OK;
    r.f.rc.establish_code = LOGOS_OK;
    CHECK_EQ(r.after(0), 2);
    CHECK_EQ(r.after(1999), 2);
    g_subscribe_code = LOGOS_OK;
    CHECK_EQ(r.after(1), 3);
    CHECK_EQ(r.f.rc.handle(r.f.rc.handle_count() - 1).subscriptions(), 1u);
    CHECK_EQ(r.ends.load(), 0);
}

// A lease that is closed in the pause tries nothing more, and tells nothing.
TEST(lease_carry_ends_with_a_close_in_the_pause) {
    Refused r(LOGOS_ERR_NOT_READY);
    r.f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
    CHECK_EQ(r.after(0), 1);
    CHECK_EQ(r.after(1000), 2);
    r.lease.close();
    for (int i = 0; i < 100; ++i) {
        r.f.now += 1000;
        CHECK(!r.lease.renew_if_due().has_value());
    }
    CHECK_EQ(r.tries(), 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(r.ends.load(), 0);
}

// While the old handle lives, its part delivers: the lease tries every 30 s and tells nothing, until that one ends.
TEST(lease_carry_waits_while_the_old_part_delivers) {
    Refused r(LOGOS_ERR_NOT_READY);
    r.f.replace_handle(r.lease);
    CHECK_EQ(r.tries(), 1);
    int tries = 1;
    for (const std::uint64_t pause : {1000u, 2000u, 4000u, 8000u, 16'000u, 30'000u, 30'000u}) {
        CHECK_EQ(r.after(pause - 1), tries);
        CHECK_EQ(r.after(1), ++tries);
    }
    CHECK_EQ(r.f.rc.handle_count(), 2u);
    CHECK_EQ(r.f.rc.handle(0).subscriptions(), 1u);
    r.f.rc.handle(0).deliver(encode_unchecked(Detail{}));
    CHECK(eventually([&] { return r.heard.load() == 1; }));
    CHECK_EQ(r.ends.load(), 0);
    r.f.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);
    CHECK_EQ(r.after(29'999), tries);
    CHECK_EQ(r.ends.load(), 0);
    CHECK_EQ(r.after(1), tries + 1);
    CHECK(eventually([&] { return r.ends.load() == 1; }));
    CHECK_EQ(r.code.load(), static_cast<int>(ErrorCode::NotReady));
}

// The consumer may release the replaced handle in its hook. That is no end of the subscription, which is made again,
// and a refusal that stays, or a contract error, is told then too.
TEST(lease_carry_goes_on_from_a_handle_the_hook_released) {
    struct Case {
        logos_error_code_t then;  // what the tries after the first one are answered
        int tries;                // until it is made, or over
    };
    for (const Case k : {Case{LOGOS_OK, 2}, Case{LOGOS_ERR_INVALID_PARAMS, 2}, Case{LOGOS_ERR_TRANSPORT, 5}}) {
        Fixture f;
        auto l = f.routes.lease(request(), f.options([](const LeaseReplacement& r) {
            Route old = r.old_route;
            old.release();
        }));
        CHECK(l.has_value());
        std::atomic<int> heard{0};
        std::atomic<int> ends{0};
        std::atomic<int> code{0};
        auto sub = ClientRoute(*l).subscribe<Detail>("e", [&](const Detail&) { heard.fetch_add(1); },
                                                     [&](ErrorCode c) {
                                                         code = static_cast<int>(c);
                                                         ends.fetch_add(1);
                                                     });
        CHECK(sub.has_value());
        const int asked = g_subscribes.load();
        g_subscribe_code = LOGOS_ERR_NOT_READY;
        f.replace_handle(*l);
        CHECK_EQ(f.rc.handle(0).released.load(), 1);
        g_subscribe_code = k.then;
        for (int i = 0; i < 30; ++i) {
            CHECK_EQ(ends.load(), 0);
            f.now += 1000;
            CHECK(l->renew_if_due().has_value());
            if (g_subscribes.load() - asked == k.tries) break;
        }
        const bool made = k.then == LOGOS_OK;
        CHECK_EQ(f.rc.handle(1).subscriptions(), made ? 1u : 0u);
        f.rc.handle(1).deliver(encode_unchecked(Detail{}));
        CHECK(eventually([&] { return made ? heard.load() == 1 : ends.load() == 1; }));
        CHECK_EQ(code.load(), static_cast<int>(k.then));
        for (int i = 0; i < 100; ++i) {
            f.now += 1000;
            CHECK(l->renew_if_due().has_value());
        }
        g_subscribe_code = LOGOS_OK;
        CHECK_EQ(g_subscribes.load() - asked, k.tries);
        CHECK_EQ(ends.load(), made ? 0 : 1);
    }
}

// [ROUTE-LEASE R6, R7; G1417] A host may run its loop inside a handler, and the lease's task with it. A subscription on
// that handler's own route is then refused by this SDK. That says nothing of the route, so it counts as no refusal.
TEST(lease_carry_does_not_count_what_the_sdk_refuses) {
    Fixture f;
    Loop loop;
    RouteSet routes = RouteSet::from_raw(&f.rc.binding, f.set, &f.svc, &loop);
    auto lease = routes.lease(request(), f.options());
    CHECK(lease.has_value());
    std::atomic<int> ends{0};
    auto sub = ClientRoute(*lease).subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode) { ends.fetch_add(1); });
    CHECK(sub.has_value());
    const int asked = g_subscribes.load();
    g_subscribe_code = LOGOS_ERR_NOT_READY;
    f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
    CHECK(lease->renew_if_due().has_value());
    CHECK_EQ(g_subscribes.load() - asked, 1);
    g_subscribe_code = LOGOS_OK;
    std::atomic<int> handled{0};
    auto h = lease->route();
    CHECK(h.has_value());
    auto own = h->subscribe_raw("e", [&](std::vector<std::uint8_t>) {
        for (int i = 0; i < 100; ++i) {
            f.now += 1000;
            CHECK(lease->renew_if_due().has_value());
            loop.run();
        }
        handled.fetch_add(1);
    });
    CHECK(own.has_value());
    f.rc.handle(1).deliver({0xa0});
    CHECK(eventually([&] { return handled.load() == 1; }));
    CHECK_EQ(g_subscribes.load() - asked, 2);  // `own` alone: this SDK has asked the binding for no other
    CHECK_EQ(ends.load(), 0);
    f.now += 1000;  // the pause has not grown meanwhile
    CHECK(lease->renew_if_due().has_value());
    f.now += 1000;
    CHECK(lease->renew_if_due().has_value());
    CHECK_EQ(g_subscribes.load() - asked, 3);
    CHECK_EQ(f.rc.handle(1).subscriptions(), 2u);
    CHECK_EQ(ends.load(), 0);
    routes.close();
    loop.run();
}

// An unsubscription that the binding refuses changes nothing, also when the handle was replaced while it was asked.
TEST(lease_carry_takes_back_one_that_could_not_leave) {
    Fixture f;
    static Fixture* fixture = nullptr;
    static RouteLease* leased = nullptr;
    RouteLease lease = f.lease();
    fixture = &f;
    leased = &lease;
    auto sub = ClientRoute(lease).subscribe<Detail>("e", [](const Detail&) {});
    CHECK(sub.has_value());
    g_on_unsubscribe = +[] { std::thread([] { fixture->replace_handle(*leased); }).join(); };
    CHECK(sub.has_value() && !sub->unsubscribe().has_value());
    CHECK_EQ(f.rc.handle_count(), 2u);
    CHECK_EQ(f.rc.handle(0).subscriptions(), 1u);
    f.now += 1000;
    CHECK(lease.renew_if_due().has_value());
    CHECK_EQ(f.rc.handle(0).subscriptions(), 0u);
    CHECK_EQ(f.rc.handle(1).subscriptions(), 1u);
    CHECK(sub.has_value() && sub->unsubscribe().has_value());
    CHECK_EQ(f.rc.handle(1).subscriptions(), 0u);
}

// [ROUTE-LEASE R6] The old handle is released while the subscription is still on it, for the new one had refused it: by
// the lease once that handle has ended, or by the consumer in its hook. That is no end of the subscription. The next
// replacement makes it again, or tells a contract error.
TEST(lease_carry_goes_on_from_a_handle_that_was_released) {
    for (const bool by_hook : {false, true}) {
        for (const logos_error_code_t then : {LOGOS_OK, LOGOS_ERR_INVALID_PARAMS}) {
            Fixture f;
            auto l = f.routes.lease(request(), f.options([by_hook](const LeaseReplacement& r) {
                Route old = r.old_route;
                if (by_hook) old.release();
            }));
            CHECK(l.has_value());
            std::atomic<int> heard{0};
            std::atomic<int> ends{0};
            std::atomic<int> code{0};
            auto sub = ClientRoute(*l).subscribe<Detail>("e", [&](const Detail&) { heard.fetch_add(1); },
                                                         [&](ErrorCode c) {
                                                             code = static_cast<int>(c);
                                                             ends.fetch_add(1);
                                                         });
            CHECK(sub.has_value());
            g_subscribe_code = LOGOS_ERR_NOT_READY;
            if (by_hook) {
                f.replace_handle(*l);
            } else {
                f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
                CHECK(l->renew_if_due().has_value());
            }
            CHECK_EQ(f.rc.handle_count(), 2u);
            CHECK_EQ(f.rc.handle(0).released.load(), 1);
            CHECK_EQ(ends.load(), 0);
            g_subscribe_code = then;
            f.replace_handle(*l);
            g_subscribe_code = LOGOS_OK;
            const bool made = then == LOGOS_OK;
            CHECK_EQ(f.rc.handle(2).subscriptions(), made ? 1u : 0u);
            f.rc.handle(2).deliver(encode_unchecked(Detail{}));
            CHECK(eventually([&] { return made ? heard.load() == 1 : ends.load() == 1; }));
            CHECK_EQ(code.load(), static_cast<int>(then));
            f.replace_handle(*l);
            CHECK_EQ(f.rc.handle(3).subscriptions(), made ? 1u : 0u);
            CHECK_EQ(ends.load(), made ? 0 : 1);
        }
    }
}

// [G339] The old handle is released while an event is decoded there, which then does not decode. The subscription goes on
// from that handle, so it ends by this event as by any other.
TEST(lease_carry_tells_an_event_that_does_not_decode_after_the_release) {
    Fixture f;
    RouteLease lease = f.lease();
    auto old = lease.route();
    CHECK(old.has_value());
    std::atomic<int> ends{0};
    std::atomic<int> code{0};
    auto sub = ClientRoute(lease).subscribe<Undecodable>("e", [](const Undecodable&) {}, [&](ErrorCode c) {
        code = static_cast<int>(c);
        ends.fetch_add(1);
    });
    CHECK(sub.has_value());
    g_subscribe_code = LOGOS_ERR_NOT_READY;
    f.replace_handle(lease);
    Undecodable::go = false;
    Undecodable::inside = false;
    f.rc.handle(0).deliver({0x01});
    CHECK(eventually([] { return Undecodable::inside.load(); }));
    std::thread releases([&] { old->release(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Undecodable::go = true;
    releases.join();
    g_subscribe_code = LOGOS_OK;
    f.replace_handle(lease);
    CHECK(eventually([&] { return ends.load() == 1; }));
    CHECK_EQ(code.load(), static_cast<int>(ErrorCode::Module));
    CHECK_EQ(f.rc.handle(f.rc.handle_count() - 1).subscriptions(), 0u);
}

// Its own ends: a resubscription refused with a contract error, the SDK's (an event that does not decode), and the
// Runtime's [SPEC RUNTIME l.961], whatever its code. Each reaches `on_end` once and is carried no more; another
// subscription of the lease goes on.
TEST(lease_carried_subscription_ends_only_by_its_own_end) {
    enum class How { Refused, Undecodable, Runtimes };
    struct Case {
        How how;
        logos_error_code_t reason;
        ErrorCode heard;
    };
    for (const Case k : {Case{How::Refused, LOGOS_ERR_INVALID_PARAMS, ErrorCode::InvalidParams},
                         Case{How::Undecodable, LOGOS_OK, ErrorCode::Module},
                         Case{How::Runtimes, LOGOS_ERR_NOT_AUTHORISED, ErrorCode::NotAuthorised},
                         Case{How::Runtimes, LOGOS_ERR_NOT_READY, ErrorCode::NotReady},
                         Case{How::Runtimes, LOGOS_ERR_TRANSPORT, ErrorCode::Transport}}) {
        Fixture f;
        RouteLease lease = f.lease();
        ClientRoute client(lease);
        std::atomic<int> ends{0};
        std::atomic<int> code{0};
        auto sub = client.subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode c) {
            code = static_cast<int>(c);
            ends.fetch_add(1);
        });
        CHECK(sub.has_value());
        if (k.how == How::Refused) {
            g_subscribe_code = k.reason;
            f.replace_handle(lease);
            g_subscribe_code = LOGOS_OK;
        } else if (k.how == How::Undecodable) {
            f.rc.handle(0).deliver({0x01});  // not a `Detail`
        } else {
            f.rc.handle(0).end_subscriptions(k.reason);
        }
        CHECK(eventually([&] { return ends.load() == 1; }));
        CHECK_EQ(code.load(), static_cast<int>(k.heard));
        CHECK_EQ(f.rc.handle(0).subscriptions(), 0u);
        std::atomic<int> other_ends{0};
        std::atomic<int> heard{0};
        auto other = client.subscribe<Detail>("e", [&](const Detail&) { heard.fetch_add(1); },
                                              [&](ErrorCode) { other_ends.fetch_add(1); });
        CHECK(other.has_value());
        f.replace_handle(lease);
        const std::size_t last = f.rc.handle_count() - 1;
        CHECK_EQ(f.rc.handle(last).subscriptions(), 1u);  // the other one alone
        f.rc.handle(last).deliver(encode_unchecked(Detail{}));
        CHECK(eventually([&] { return heard.load() == 1; }));
        CHECK_EQ(ends.load(), 1);
        // A closed lease ends a carried subscription, without `on_end`.
        lease.close();
        CHECK_EQ(f.rc.handle(last).subscriptions(), 0u);
        CHECK_EQ(other_ends.load(), 0);
    }
}

// [ROUTE-LEASE R6; G1412] Events that wait for a slow handler at a replacement are delivered, before those of the new
// handle, one at a time; and the replacement does not wait for the handler.
TEST(lease_carry_loses_no_event_that_waits) {
    Fixture f;
    RouteLease lease = f.lease();
    ClientRoute client(lease);
    std::mutex mu;
    std::vector<std::uint64_t> heard;
    std::atomic<bool> go{false};
    std::atomic<int> inside{0};
    std::atomic<int> most{0};
    auto sub = client.subscribe<Detail>("e", [&](const Detail& d) {
        most = (std::max)(most.load(), inside.fetch_add(1) + 1);
        (void)eventually([&] { return go.load(); });
        std::lock_guard<std::mutex> lock(mu);
        heard.push_back(number_of(d));
        inside.fetch_sub(1);
    });
    CHECK(sub.has_value());
    f.rc.handle(0).deliver(numbered(1));
    CHECK(eventually([&] { return inside.load() == 1; }));
    f.rc.handle(0).deliver(numbered(2));
    f.rc.handle(0).deliver(numbered(3));
    f.replace_handle(lease);  // returns, with the handler still in 1
    CHECK_EQ(inside.load(), 1);
    f.rc.handle(1).deliver(numbered(4));
    f.replace_handle(lease);  // and again: a part that has not taken over yet is replaced
    f.rc.handle(2).deliver(numbered(5));
    // [ROUTE-LEASE R5] A handle whose events still wait is not released, although it ended.
    f.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.handle(0).released.load(), 0);
    go = true;
    CHECK(eventually([&] {
        std::lock_guard<std::mutex> lock(mu);
        return heard.size() == 5u;
    }));
    CHECK((heard == std::vector<std::uint64_t>{1, 2, 3, 4, 5}));
    CHECK_EQ(most.load(), 1);
    CHECK(eventually([&] {
        (void)lease.route();
        return f.rc.handle(0).released.load() == 1;
    }));
}

// [G339, G1412] A move alone ends nothing, but while one handler call is held no more than two bounds of events wait,
// of however many handles: the next one ends the subscription, after them. `late`: that one comes to a new handle
// before the lease has moved the subscription there.
TEST(lease_carry_has_one_limit_over_all_moves) {
    constexpr std::uint64_t kLimit = 2u * kMaxSubscriptionDeliveries;
    constexpr std::uint64_t kEach = 600;  // for each handle: under its own bound
    for (const bool late : {false, true}) {
        Fixture f;
        RouteLease lease = f.lease();
        ClientRoute client(lease);
        std::mutex mu;
        std::vector<std::uint64_t> heard;
        std::atomic<bool> go{false};
        std::atomic<int> inside{0};
        std::atomic<int> ends{0};
        std::atomic<int> code{0};
        auto sub = client.subscribe<Detail>("e", [&](const Detail& d) {
            inside = 1;
            (void)eventually([&] { return go.load(); });
            std::lock_guard<std::mutex> lock(mu);
            heard.push_back(number_of(d));
        }, [&](ErrorCode c) {
            code = static_cast<int>(c);
            ends.fetch_add(1);
        });
        CHECK(sub.has_value());
        std::uint64_t sent = 0;
        const auto deliver = [&](std::uint64_t count) {
            MockHandle& last = f.rc.handle(f.rc.handle_count() - 1);
            for (std::uint64_t i = 0; i < count; ++i) last.deliver(numbered(++sent));
        };
        deliver(1);
        CHECK(eventually([&] { return inside.load() == 1; }));
        for (int move = 0; move < 3; ++move) {
            deliver(kEach);
            f.replace_handle(lease);
        }
        if (late) {
            const Pause pause("subscribed again", [&] { deliver(kEach); });
            f.replace_handle(lease);
            CHECK(pause.reached());
        } else {
            deliver(kEach);
            f.replace_handle(lease);
        }
        deliver(kEach);
        f.replace_handle(lease);
        CHECK_EQ(ends.load(), 0);  // after what waits
        go = true;
        CHECK(eventually([&] { return ends.load() == 1; }));
        CHECK_EQ(code.load(), static_cast<int>(ErrorCode::Module));
        {
            std::lock_guard<std::mutex> lock(mu);
            CHECK_EQ(heard.size(), kLimit + 1);  // and the one that was held
            for (std::size_t i = 0; i < heard.size(); ++i) {
                if (heard[i] != i + 1) {
                    CHECK_EQ(heard[i], i + 1);
                    break;
                }
            }
        }
        f.replace_handle(lease);
        CHECK_EQ(f.rc.handle(f.rc.handle_count() - 1).subscriptions(), 0u);
        CHECK_EQ(ends.load(), 1);
    }
}

// The same when it ends: an end that waits behind the events is told once, after them, whichever part it came to.
TEST(lease_carry_keeps_an_end_that_waits) {
    for (const bool own : {true, false}) {
        Fixture f;
        RouteLease lease = f.lease();
        ClientRoute client(lease);
        std::atomic<bool> go{false};
        std::atomic<int> inside{0};
        std::atomic<int> events{0};
        std::atomic<int> ends{0};
        std::atomic<int> events_at_end{-1};
        auto sub = client.subscribe<Detail>("e", [&](const Detail&) {
            inside = 1;
            (void)eventually([&] { return go.load(); });
            events.fetch_add(1);
        }, [&](ErrorCode) {
            events_at_end = events.load();
            ends.fetch_add(1);
        });
        CHECK(sub.has_value());
        f.rc.handle(0).deliver(encode_unchecked(Detail{}));
        CHECK(eventually([&] { return inside.load() == 1; }));
        f.rc.handle(0).deliver(encode_unchecked(Detail{}));
        if (own) f.rc.handle(0).end_subscriptions(LOGOS_ERR_NOT_AUTHORISED);
        f.replace_handle(lease);
        if (!own) f.rc.handle(1).end_subscriptions(LOGOS_ERR_NOT_AUTHORISED);
        go = true;
        CHECK(eventually([&] { return ends.load() == 1; }));
        CHECK_EQ(events_at_end.load(), 2);
        f.replace_handle(lease);
        CHECK_EQ(ends.load(), 1);
        CHECK_EQ(f.rc.handle(2).subscriptions(), 0u);
    }
}

// [ROUTE-LEASE R6] And when that part tells it before the lease has noted that it is the subscription's: the end of the
// old part, which it took over, or its own.
TEST(lease_carry_hears_an_end_that_overtakes_it) {
    for (const bool own : {true, false}) {
        Fixture f;
        RouteLease lease = f.lease();
        ClientRoute client(lease);
        std::atomic<bool> go{false};
        std::atomic<int> inside{0};
        std::atomic<int> ends{0};
        auto sub = client.subscribe<Detail>("e", [&](const Detail&) {
            inside = 1;
            (void)eventually([&] { return go.load(); });
        }, [&](ErrorCode) { ends.fetch_add(1); });
        CHECK(sub.has_value());
        f.rc.handle(0).deliver(encode_unchecked(Detail{}));
        CHECK(eventually([&] { return inside.load() == 1; }));
        if (own) f.rc.handle(0).end_subscriptions(LOGOS_ERR_NOT_AUTHORISED);
        const Pause pause("handed over", [&] {
            if (!own) f.rc.handle(1).end_subscriptions(LOGOS_ERR_NOT_AUTHORISED);
            go = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));  // the end has come to the lease
        });
        f.replace_handle(lease);
        CHECK(pause.reached());
        CHECK(eventually([&] { return ends.load() == 1; }));
        f.replace_handle(lease);
        CHECK_EQ(ends.load(), 1);
        CHECK_EQ(f.rc.handle(2).subscriptions(), 0u);
    }
}

// --- R7 -------------------------------------------------------------------------------------------

TEST(lease_retries_once_on_another_handle_only_when_safe) {
    struct Case {
        logos_error_code_t code;
        int attempts;
    };
    for (const Case c : {Case{LOGOS_ERR_NOT_AUTHORISED, 2}, Case{LOGOS_ERR_NOT_READY, 2}, Case{LOGOS_ERR_TRANSPORT, 1},
                         Case{LOGOS_ERR_TIMEOUT, 1}, Case{LOGOS_ERR_MODULE, 1}, Case{LOGOS_ERR_CANCELLED, 1}}) {
        Fixture f;
        RouteLease lease = f.lease();
        auto h1 = lease.route();
        CHECK(h1.has_value());
        f.rc.handle(0).code = c.code;
        int attempts = 0;
        std::vector<std::uint64_t> on;
        auto r = lease.call([&](const Route& route) {
            ++attempts;
            on.push_back(route.route_id());
            return route.call_raw("m", kEmptyMap);
        });
        CHECK_EQ(attempts, c.attempts);
        if (c.attempts == 2) {
            CHECK(r.has_value());
            CHECK(on.size() == 2u && on[0] != on[1]);  // never on the handle that refused
            CHECK_EQ(f.rc.renews.load(), 1);           // the route was live: renewed
        } else {
            CHECK(!r.has_value() && r.error().code == from_c(c.code));
            CHECK_EQ(f.rc.renews.load(), 0);
        }
    }
}

TEST(lease_retries_no_more_than_once) {
    Fixture f;
    RouteLease lease = f.lease();
    CHECK(lease.route().has_value());
    f.rc.handle(0).code = LOGOS_ERR_NOT_AUTHORISED;
    int attempts = 0;
    auto r = lease.call([&](const Route& route) {
        ++attempts;
        if (f.rc.handle_count() > 1) f.rc.handle(1).code = LOGOS_ERR_NOT_AUTHORISED;
        return route.call_raw("m", kEmptyMap);
    });
    CHECK_EQ(attempts, 2);
    CHECK(!r.has_value() && r.error().code == ErrorCode::NotAuthorised);
    // No other handle to be had: the first failure stands.
    Fixture g;
    RouteLease other = g.lease();
    CHECK(other.route().has_value());
    g.rc.handle(0).code = LOGOS_ERR_NOT_READY;
    g.rc.renew_code = LOGOS_ERR_TRANSPORT;
    attempts = 0;
    auto s = other.call([&](const Route& route) {
        ++attempts;
        return route.call_raw("m", kEmptyMap);
    });
    CHECK_EQ(attempts, 1);
    CHECK(!s.has_value() && s.error().code == ErrorCode::NotReady);
    // [ROUTE-LEASE R4; G1408] A renewal refused after the handle refused the call says that the route is over.
    g.rc.renew_code = LOGOS_ERR_NOT_READY;
    attempts = 0;
    s = other.call([&](const Route& route) {
        ++attempts;
        return route.call_raw("m", kEmptyMap);
    });
    CHECK_EQ(attempts, 2);
    CHECK(s.has_value());
    CHECK_EQ(other.runtime_route_id(), std::string("route-2"));
}

// [ROUTE-LEASE R7] A thread that may not block is refused by this SDK, on every handle: no retry, and nothing starts,
// not even the renewal that is due. With a Runtime that refuses, a retry would open a second route.
TEST(lease_blocking_call_where_none_may_block_starts_nothing) {
    Fixture f;
    RouteLease lease = f.lease();
    ClientRoute client(lease);
    CHECK(lease.route().has_value());
    f.now = kT0 + kValidity - 1000;  // due
    {
        const NonBlockingThreadGuard guard;
        for (int i = 0; i < 6; ++i) {
            if (i == 5) f.rc.renew_code = LOGOS_ERR_NOT_READY;
            auto r = client.call_typed<Detail, Detail>("m", Detail{});
            CHECK(!r.has_value() && r.error().code == ErrorCode::NotReady);
        }
        CHECK_EQ(f.rc.prepared_count(), 0u);
    }
    f.rc.renew_code = LOGOS_OK;
    // The app's own function is given the handle, so the lease knows the cause only from what it returns.
    f.now = kT0;
    int attempts = 0;
    {
        const NonBlockingThreadGuard guard;
        auto r = lease.call([&](const Route& route) {
            ++attempts;
            return route.call_raw("m", kEmptyMap);
        });
        CHECK(!r.has_value() && !retry_is_safe(r.error()));
        CHECK_EQ(f.rc.prepared_count(), 0u);
    }
    CHECK_EQ(attempts, 1);
    CHECK_EQ(f.rc.renews.load(), 0);
    CHECK_EQ(f.rc.establishes.load(), 1);
    CHECK_EQ(f.rc.handle_count(), 1u);
    CHECK_EQ(f.rc.handle(0).calls.load(), 0);
    CHECK_EQ(f.replacements(), 0u);
}

// [ROUTE-LEASE R4, R7] Inside a handler of its route a handle refuses a blocking call. Another handle for the same
// route takes it; when the Runtime refuses the renewal, the first failure stands and no second route opens, unless the
// handle has ended.
TEST(lease_blocking_call_in_a_handler_opens_no_second_route) {
    enum class Handle { Lives, HasEnded, EndsMeanwhile };
    for (const Handle handle : {Handle::Lives, Handle::HasEnded, Handle::EndsMeanwhile}) {
        const bool lives = handle == Handle::Lives;
        Fixture f;
        RouteLease lease = f.lease();
        ClientRoute client(lease);
        std::atomic<int> code{-1};
        auto sub = client.subscribe<Detail>("e", [&](const Detail&) {
            if (handle == Handle::HasEnded) f.rc.handle(1).end(LOGOS_ERR_TRANSPORT);
            auto r = client.call_typed<Detail, Detail>("m", Detail{});
            code = r ? 0 : static_cast<int>(r.error().code);
        });
        CHECK(sub.has_value());
        f.rc.handle(0).deliver(numbered(1));
        CHECK(eventually([&] { return code.load() == 0; }));
        CHECK(eventually([&] { return f.rc.handle(1).subscriptions() == 1u; }));
        CHECK_EQ(f.rc.handle_count(), 2u);
        CHECK_EQ(f.rc.renews.load(), 1);
        CHECK_EQ(f.rc.establishes.load(), 1);
        code = -1;
        f.rc.renew_code = LOGOS_ERR_NOT_READY;
        if (handle == Handle::EndsMeanwhile) {
            f.rc.before_blocking = [&](std::string_view method) {
                if (method == "renew_route") f.rc.handle(1).end(LOGOS_ERR_TRANSPORT);
            };
        }
        f.rc.handle(1).deliver(numbered(2));
        CHECK(eventually([&] { return code.load() != -1; }));
        CHECK_EQ(code.load(), lives ? static_cast<int>(LOGOS_ERR_NOT_READY) : 0);
        CHECK_EQ(f.rc.renews.load(), 2);
        CHECK_EQ(f.rc.establishes.load(), lives ? 1 : 2);
        CHECK_EQ(f.rc.handle_count(), lives ? 2u : 3u);
    }
}

// [ROUTE-LEASE R4, R7] A call that the Runtime refused waits for the renewal that a handler's call began. That refusal
// counts, so the refused renewal opens the route again, for both.
TEST(lease_refused_call_joins_a_renewal_begun_in_a_handler) {
    Fixture f;
    RouteLease lease = f.lease();
    ClientRoute client(lease);
    std::atomic<bool> renewing{false};
    std::atomic<bool> go{false};
    f.rc.before_blocking = [&](std::string_view method) {
        if (method != "renew_route") return;
        renewing = true;
        (void)eventually([&] { return go.load(); });
    };
    std::atomic<int> code{-1};
    auto sub = client.subscribe<Detail>("e", [&](const Detail&) {
        auto r = client.call_typed<Detail, Detail>("m", Detail{});
        code = r ? 0 : static_cast<int>(r.error().code);
    });
    CHECK(sub.has_value());
    f.rc.renew_code = LOGOS_ERR_NOT_READY;
    std::atomic<bool> has_handle{false};
    std::atomic<bool> asked{false};
    std::atomic<int> other{-1};
    // It has its handle before the renewal begins, and is refused while that runs.
    std::thread caller([&] {
        int attempts = 0;
        auto r = lease.call([&](const Route& route) {
            const bool first = ++attempts == 1;
            has_handle = true;
            if (first) {
                (void)eventually([&] { return renewing.load(); });
                f.rc.handle(0).code = LOGOS_ERR_NOT_READY;
            }
            auto out = route.call_raw("m", kEmptyMap);
            if (first) asked = true;
            return out;
        });
        other = r ? 0 : static_cast<int>(r.error().code);
    });
    CHECK(eventually([&] { return has_handle.load(); }));
    f.rc.handle(0).deliver(numbered(1));
    CHECK(eventually([&] { return asked.load(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // until it waits
    go = true;
    caller.join();
    CHECK(eventually([&] { return code.load() != -1; }));
    CHECK_EQ(other.load(), 0);
    CHECK_EQ(code.load(), 0);
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 2);
}

// [ROUTE-LEASE R6, R7; G1412] Such a call replaces the handle whose handler is running. Events that wait behind it are
// heard once each and in their order, although each of their handlers calls too.
TEST(lease_call_in_a_handler_loses_no_event) {
    Fixture f;
    RouteLease lease = f.lease();
    ClientRoute client(lease);
    std::mutex mu;
    std::vector<std::uint64_t> heard;
    std::atomic<bool> go{false};
    std::atomic<int> inside{0};
    std::atomic<int> failed{0};
    auto sub = client.subscribe<Detail>("e", [&](const Detail& d) {
        inside.fetch_add(1);
        (void)eventually([&] { return go.load(); });
        if (!client.call_typed<Detail, Detail>("m", Detail{})) failed.fetch_add(1);
        std::lock_guard<std::mutex> lock(mu);
        heard.push_back(number_of(d));
    });
    CHECK(sub.has_value());
    const auto count = [&] {
        std::lock_guard<std::mutex> lock(mu);
        return heard.size();
    };
    std::uint64_t next = 0;
    std::vector<std::uint64_t> sent;
    for (int round = 0; round < 3; ++round) {
        const std::size_t at = f.rc.handle_count() - 1;
        CHECK_EQ(f.rc.handle(at).subscriptions(), 1u);
        go = false;
        const int before = inside.load();
        for (int i = 0; i < 4; ++i) {
            sent.push_back(++next);
            f.rc.handle(at).deliver(numbered(next));
        }
        CHECK(eventually([&] { return inside.load() == before + 1; }));  // one runs, three wait
        go = true;
        CHECK(eventually([&] { return count() == sent.size(); }));
        // The subscription goes on on the newest handle alone.
        CHECK(eventually([&] {
            const std::size_t last = f.rc.handle_count() - 1;
            return last > at && f.rc.handle(last).subscriptions() == 1u && f.rc.handle(at).subscriptions() == 0u;
        }));
    }
    {
        std::lock_guard<std::mutex> lock(mu);
        CHECK(heard == sent);
    }
    CHECK_EQ(failed.load(), 0);
    CHECK_EQ(f.rc.establishes.load(), 1);
}

// --- R9, and the lease's end ---------------------------------------------------------------------------

TEST(lease_typed_client_follows_the_lease) {
    Fixture f;
    RouteLease lease = f.lease();
    ClientRoute client(lease);
    CHECK(static_cast<bool>(client));
    CHECK(!client.route());
    CHECK((client.call_typed<Detail, Detail>("m", Detail{}).has_value()));
    CHECK_EQ(f.rc.establishes.load(), 1);
    // Past the route's end the client's next call re-opens.
    f.rc.revoke("route-1");
    f.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);
    CHECK((client.call_typed<Detail, Detail>("m", Detail{}).has_value()));
    CHECK_EQ(f.rc.establishes.load(), 2);
    CHECK_EQ(f.rc.renews.load(), 1);
    // A refused preparation is retried on another handle, which gets the callback.
    f.rc.handle(1).code = LOGOS_ERR_NOT_AUTHORISED;
    int done = 0;
    auto prep = client.prepare_typed<Detail, Detail>("m", Detail{}, std::nullopt, [&](Result<Detail>) { ++done; });
    CHECK(prep.has_value());
    CHECK_EQ(f.rc.renews.load(), 2);
    CHECK_EQ(f.rc.handle(2).prepared.size(), 1u);
    prep->release();
}

TEST(lease_closes_with_its_route_set) {
    Fixture f;
    RouteLease lease = f.lease();
    RouteLease other = f.lease();
    // `close` releases the handles and closes the route at the Runtime; nothing opens again.
    CHECK(other.route().has_value());
    CHECK_EQ(f.rc.handle_count(), 1u);
    other.close();
    CHECK_EQ(f.rc.closes.load(), 1);
    CHECK_EQ(f.rc.handle(0).released.load(), 1);
    auto after = other.route();
    CHECK(!after.has_value() && after.error().code == ErrorCode::NotReady);
    CHECK(!other.renew_if_due().has_value());
    CHECK_EQ(f.rc.establishes.load(), 1);
    // The route set's close closes its leases.
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.establishes.load(), 2);
    f.routes.close();
    CHECK_EQ(f.rc.handle(1).released.load(), 1);
    auto r = lease.route();
    CHECK(!r.has_value() && r.error().code == ErrorCode::NotReady);
    CHECK_EQ(f.rc.establishes.load(), 2);
    // [ROUTE-LEASE R11] And closes their routes by name, once each.
    CHECK_EQ(f.rc.closes.load(), 2);
    lease.close();
    CHECK_EQ(f.rc.closes.load(), 2);
}

// [ROUTE-LEASE R12] What the module gave the lease goes with the close, although a copy of the lease lives on.
TEST(lease_close_lets_go_of_what_it_was_given) {
    Fixture f;
    const auto held = std::make_shared<int>(0);
    LeaseOptions o;
    o.clock = [held, &f] { return f.now.load(); };
    o.monotonic = [held] { return std::uint64_t{1}; };
    o.on_replaced = [held](const LeaseReplacement&) {};
    o.on_end = [held](ErrorCode) {};
    auto lease = f.routes.lease(request(), std::move(o));
    CHECK(lease.has_value() && lease->route().has_value());
    o = LeaseOptions{};
    CHECK_EQ(held.use_count(), 5);
    lease->close();
    CHECK_EQ(held.use_count(), 1);
    CHECK(!lease->route().has_value());
    lease->close();
}

// The last copy of a lease closes it; a subscription made through it is one.
TEST(lease_closes_with_its_last_copy) {
    Fixture f;
    std::optional<Subscription> sub;
    {
        RouteLease lease = f.lease();
        const RouteLease copy = lease;
        lease = RouteLease{};
        CHECK(copy.route().has_value());
        auto s = ClientRoute(copy).subscribe<Detail>("e", [](const Detail&) {});
        CHECK(s.has_value());
        if (s) sub.emplace(std::move(*s));
    }
    CHECK_EQ(f.rc.closes.load(), 0);
    CHECK_EQ(f.rc.handle(0).subscriptions(), 1u);
    sub.reset();
    CHECK_EQ(f.rc.closes.load(), 1);
    CHECK_EQ(f.rc.handle(0).subscriptions(), 0u);
    CHECK_EQ(f.rc.handle(0).released.load(), 1);
    { RouteLease unused = f.lease(); }  // never opened: nothing to close
    CHECK_EQ(f.rc.closes.load(), 1);
}

// --- RUNTIME §9.3.16: renew_route_response.session outcome & effective expiry bounds -------------

TEST(lease_renewal_session_continued_caps_expiry_and_tracks_revision) {
    // 1. `session.expires_at` earlier than `route.expires_at` caps lease expiry.
    {
        Fixture f;
        RouteLease lease = f.lease();
        CHECK(lease.route().has_value());
        CHECK(lease.expires_at() == kT0 + kValidity);

        const std::uint64_t t_renew = kT0 + kValidity - 1000u;
        f.now = t_renew;
        f.rc.renew_cfg = MockRc::RenewConfig{
            .active = true,
            .include_invocation = false,
            .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/1u,
                                      /*expires_at=*/t_renew + 20'000u, /*valid_for_ms=*/50'000u},
            .override_route_expires_at = std::optional<std::uint64_t>(t_renew + 60'000u),
            .advance_clock_ms = 0u,
        };
        CHECK(lease.renew_if_due().has_value());
        CHECK(lease.expires_at() == t_renew + 20'000u);

        // 2. `attempt_start_ms + session.valid_for_ms` earlier than both `session.expires_at` and `route.expires_at`
        //    caps lease expiry, even when the clock advances during `renew_route`.
        const std::uint64_t t_renew2 = t_renew + 19'000u;
        f.now = t_renew2;
        f.rc.renew_cfg = MockRc::RenewConfig{
            .active = true,
            .include_invocation = false,
            .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/2u,
                                      /*expires_at=*/t_renew2 + 40'000u, /*valid_for_ms=*/15'000u},
            .override_route_expires_at = std::optional<std::uint64_t>(t_renew2 + 60'000u),
            .advance_clock_ms = 2'000u,  // attempt_start is t_renew2, finish is t_renew2 + 2s
        };
        CHECK(lease.renew_if_due().has_value());
        CHECK(lease.expires_at() == t_renew2 + 15'000u);

        // 3. Non-advancing `session.revision` (equal or lower) is rejected without advancing `expires_at`.
        const std::uint64_t t_renew3 = t_renew2 + 14'000u;
        f.now = t_renew3;
        f.rc.renew_cfg = MockRc::RenewConfig{
            .active = true,
            .include_invocation = false,
            .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/2u,
                                      /*expires_at=*/t_renew3 + 30'000u, /*valid_for_ms=*/30'000u},
            .override_route_expires_at = std::optional<std::uint64_t>(t_renew3 + 60'000u),
            .advance_clock_ms = 0u,
        };
        auto stale_res = lease.renew_if_due();
        CHECK(!stale_res && stale_res.error().code == ErrorCode::NotReady);
        CHECK(lease.expires_at() == t_renew2 + 15'000u);  // predecessor bound preserved!

        // 4. `valid_for_ms == 0` is rejected without advancing `expires_at`. (On demand, so not held by the pause; that
        //    form answers that the Runtime renewed the route, whatever it gained [G1411].)
        f.rc.renew_cfg.session->revision = 3u;
        f.rc.renew_cfg.session->valid_for_ms = 0u;
        CHECK(lease.renew_now().has_value());
        CHECK(lease.expires_at() == t_renew2 + 15'000u);

        // 5. Already-elapsed bound (`bound <= now()`) is rejected without advancing `expires_at`.
        f.rc.renew_cfg.session->valid_for_ms = 30'000u;
        f.rc.renew_cfg.session->expires_at = t_renew3;  // == now()
        CHECK(lease.renew_now().has_value());
        CHECK(lease.expires_at() == t_renew2 + 15'000u);

        // 6. Saturating addition on huge `valid_for_ms` does not overflow and uses `min(session.expires_at, route.expires_at)`.
        f.rc.renew_cfg.session->revision = 3u;
        f.rc.renew_cfg.session->expires_at = t_renew3 + 25'000u;
        f.rc.renew_cfg.session->valid_for_ms = (std::numeric_limits<std::uint64_t>::max)();
        CHECK(lease.renew_now().has_value());
        CHECK(lease.expires_at() == t_renew3 + 25'000u);
    }

    // 7. When `route.expires_at` is absent on `renew_route`, `continued` still installs finite session expiry.
    {
        Fixture f;
        RouteLease lease = f.lease();
        CHECK(lease.route().has_value());
        const std::uint64_t t_renew = kT0 + kValidity - 1000u;
        f.now = t_renew;
        f.rc.renew_cfg = MockRc::RenewConfig{
            .active = true,
            .include_invocation = false,
            .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/1u,
                                      /*expires_at=*/t_renew + 12'000u, /*valid_for_ms=*/20'000u},
            .override_route_expires_at = std::optional<std::uint64_t>(std::nullopt),
            .advance_clock_ms = 0u,
        };
        CHECK(lease.renew_if_due().has_value());
        CHECK(lease.expires_at() == t_renew + 12'000u);
    }
}

TEST(lease_renewal_session_not_continued_and_unconfirmed) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h0 = lease.route();
    CHECK(h0.has_value());

    // First a session at revision 5, on the same handle.
    const std::uint64_t t1 = kT0 + kValidity - 2000u;
    f.now = t1;
    f.rc.renew_cfg = MockRc::RenewConfig{
        .active = true,
        .include_invocation = false,
        .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/5u,
                                  /*expires_at=*/t1 + 30'000u, /*valid_for_ms=*/30'000u},
        .override_route_expires_at = std::optional<std::uint64_t>(t1 + 60'000u),
        .advance_clock_ms = 0u,
    };
    auto h1 = lease.route();
    CHECK(h1.has_value() && h1->route_id() == h0->route_id());
    const std::uint64_t pred_exp = t1 + 30'000u;
    CHECK(lease.expires_at() == pred_exp);

    // 1. `unconfirmed`: MUST NOT materialize or advance `expires_at`; keeps the live handle under its old bound.
    const std::uint64_t t2 = pred_exp - 2000u;
    f.now = t2;
    f.rc.renew_cfg = MockRc::RenewConfig{
        .active = true,
        .include_invocation = false,
        .session = RenewalSession{RenewalSessionOutcome::Unconfirmed, 0u, 0u, 0u},
        .override_route_expires_at = std::optional<std::uint64_t>(t2 + 60'000u),
        .advance_clock_ms = 0u,
    };
    auto r_unc = lease.renew_if_due();
    CHECK(!r_unc && r_unc.error().code == ErrorCode::NotReady);
    CHECK(lease.expires_at() == pred_exp);
    CHECK_EQ(f.rc.handle_count(), 1u);
    auto live_handle = lease.route(1000u);  // 2 s left fit a deadline of 1 s
    CHECK(live_handle.has_value() && live_handle->route_id() == h0->route_id());

    // 2. `not-continued` WITHOUT `invocation`: the same.
    f.rc.renew_cfg.session = RenewalSession{RenewalSessionOutcome::NotContinued, 0u, 0u, 0u};
    f.now = t2 + 500u;  // past the pause
    auto r_nc_no_inv = lease.renew_if_due();
    CHECK(!r_nc_no_inv && r_nc_no_inv.error().code == ErrorCode::NotReady);
    CHECK(lease.expires_at() == pred_exp);
    CHECK_EQ(f.rc.handle_count(), 1u);

    // 3. WITH `invocation`: one new handle. The end stays: beside a live handle the new one may be on the old session.
    f.rc.renew_cfg.include_invocation = true;
    CHECK(lease.renew_now().has_value());
    CHECK_EQ(f.rc.handle_count(), 2u);
    CHECK_EQ(f.replacements(), 1u);
    CHECK(lease.expires_at() == pred_exp);
    // The same answer again, as long as an earlier exchange is pending [SPEC RUNTIME l.3602-3604]: kept, and failed.
    f.now = t2 + 1'000u;
    auto r_again = lease.renew_if_due();
    CHECK(!r_again && r_again.error().code == ErrorCode::NotReady);
    CHECK_EQ(f.rc.handle_count(), 2u);

    // 4. `continued` on the new session counts its revisions from anew, and moves the end.
    f.rc.renew_cfg.session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/1u,
                                            /*expires_at=*/t2 + 25'000u, /*valid_for_ms=*/25'000u};
    CHECK(lease.renew_now().has_value());
    CHECK(lease.expires_at() == t2 + 25'000u);
    CHECK_EQ(f.rc.handle_count(), 2u);

    // 5. A handle that ended is replaced on each `not-continued` with a descriptor, and the end is the new one's.
    f.rc.renew_cfg.session = RenewalSession{RenewalSessionOutcome::NotContinued, 0u, 0u, 0u};
    for (std::size_t i = 1; i < 3; ++i) {
        f.rc.handle(i).end(LOGOS_ERR_TRANSPORT);
        CHECK(lease.route().has_value());
        CHECK_EQ(f.rc.handle_count(), i + 2);
        CHECK(lease.expires_at() == t2 + 60'000u);
    }
}

}  // namespace
