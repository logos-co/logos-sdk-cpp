// tests/test_c5_lease_term.cpp: what a route lease decides without any I/O (logos-sdk-common docs/ROUTE-LEASE.md):
// `detail::LeaseLimit` and `detail::LeaseTerm` (R2, R3, R11), and `detail::read_renewal`, the meaning of each answer of
// `renew_route` (R2).
#include "check.hpp"

#include <logos/sdk/consumer.hpp>
#include <logos/sdk/lease_term.hpp>

#include <cstdint>
#include <limits>
#include <optional>

namespace {

using namespace logos::sdk;
using detail::LeaseLimit;
using detail::LeasePlan;
using detail::LeaseStep;
using detail::LeaseTerm;
using detail::LeaseTime;
using detail::RenewalContext;

constexpr std::uint64_t kWall = 1'767'225'600'000u;
constexpr LeaseTime at(std::uint64_t ms) { return {kWall + ms, 1000u + ms}; }
constexpr std::uint64_t kMax = (std::numeric_limits<std::uint64_t>::max)();

LeaseTerm term_of(std::uint64_t validity) {
    LeaseTerm t;
    CHECK(t.take(LeaseLimit::at_wall(kWall + validity, at(0)), at(0), /*fresh=*/true));
    return t;
}

// [G1401] Each clock can only take time away.
TEST(lease_term_counts_the_smaller_of_two_clocks) {
    const LeaseLimit l = LeaseLimit::at_wall(kWall + 60'000u, at(0));
    CHECK_EQ(l.left(at(10'000)), 50'000);
    CHECK_EQ(l.left({kWall - 3'600'000u, 1000u + 10'000u}), 50'000);  // the wall clock was set back an hour
    CHECK_EQ(l.left({kWall + 59'000u, 1000u + 10'000u}), 1'000);      // or the monotonic one slept
    CHECK_EQ(l.left(at(61'000)), -1'000);
    // An end in the past, and one before the monotonic clock's start.
    CHECK_EQ(LeaseLimit::at_wall(kWall - 500u, at(0)).left(at(0)), -500);
    CHECK_EQ(LeaseLimit::at_wall(kWall - 5'000u, at(0)).left(at(0)), -5'000);
    // Nothing wraps.
    CHECK_EQ(LeaseLimit::after(at(5), kMax).wall, kMax);
    CHECK_EQ(LeaseLimit::after(at(5), kMax).left(at(5)), detail::kNoLeaseEnd);
    CHECK_EQ(LeaseLimit::at_wall(kMax, at(0)).left(at(0)), detail::kNoLeaseEnd);
    CHECK_EQ(detail::ms_between(kMax, 0), -detail::kNoLeaseEnd);
}

TEST(lease_term_is_due_at_a_tenth_or_five_seconds) {
    LeaseTerm t = term_of(600'000);
    CHECK(!t.due(at(540'000), std::nullopt));
    CHECK(t.due(at(540'001), std::nullopt));
    LeaseTerm s = term_of(20'000);
    CHECK(!s.due(at(15'000), std::nullopt));
    CHECK(s.due(at(15'001), std::nullopt));
    // For a deadline longer than what is left.
    CHECK(!s.due(at(0), 20'000u));
    CHECK(s.due(at(0), 20'001u));
    CHECK(s.due(at(0), kMax));
    CHECK(s.fits(at(0), 20'000u) && !s.fits(at(0), 20'001u) && !s.fits(at(0), kMax));
    CHECK(!s.fits(at(20'000), std::nullopt) && !s.fits(at(20'000), 0u));
    // A validity of nothing at all is always due; no end never is.
    LeaseTerm z;
    (void)z.take(LeaseLimit::at_wall(kWall, at(0)), at(0), true);
    CHECK(z.due(at(0), std::nullopt));
    LeaseTerm none;
    CHECK(none.take(std::nullopt, at(0), true));
    CHECK(!none.due(at(1'000'000), kMax) && none.fits(at(1'000'000), kMax));
    CHECK_EQ(none.left(at(1'000'000)), detail::kNoLeaseEnd);
}

// [G1400] What moves the end, and what that gains.
TEST(lease_term_takes_an_end) {
    LeaseTerm t = term_of(60'000);
    CHECK_EQ(t.validity, 60'000);
    // Later: a gain.
    CHECK(t.take(LeaseLimit::at_wall(kWall + 110'000u, at(50'000)), at(50'000), false));
    CHECK_EQ(t.validity, 60'000);
    CHECK_EQ(t.left(at(50'000)), 60'000);
    // The same again gains nothing, and the validity stays that of when it was learned.
    CHECK(!t.take(LeaseLimit::at_wall(kWall + 110'000u, at(105'000)), at(105'000), false));
    CHECK_EQ(t.validity, 60'000);
    // Also with a wall clock set back meanwhile: the monotonic end does not move out with it.
    const LeaseTime back{kWall, 1000u + 105'000u};
    CHECK(!t.take(LeaseLimit::at_wall(kWall + 110'000u, back), back, false));
    CHECK_EQ(t.left(back), 5'000);
    // Sooner: taken over, and no gain.
    CHECK(!t.take(LeaseLimit::at_wall(kWall + 108'000u, at(105'000)), at(105'000), false));
    CHECK_EQ(t.left(at(105'000)), 3'000);
    // Away: a gain. And back.
    CHECK(t.take(std::nullopt, at(105'000), false));
    CHECK(!t.take(std::nullopt, at(105'000), false));
    CHECK(!t.take(LeaseLimit::at_wall(kWall + 200'000u, at(105'000)), at(105'000), false));
    CHECK_EQ(t.left(at(105'000)), 95'000);
    // A fresh handle's counts anew, the same moment or not.
    (void)t.take(LeaseLimit::at_wall(kWall + 200'000u, at(190'000)), at(190'000), true);
    CHECK_EQ(t.validity, 10'000);
}

// [ROUTE-LEASE R11; G1403]
TEST(lease_term_is_capped_by_an_admission) {
    LeaseTerm t;
    t.cap = LeaseLimit::at_wall(kWall + 100'000u, at(0));
    CHECK(t.take(LeaseLimit::at_wall(kWall + 60'000u, at(0)), at(0), true));
    CHECK(!t.at_cap() && t.due(at(56'000), std::nullopt));
    CHECK(t.take(LeaseLimit::at_wall(kWall + 116'000u, at(56'000)), at(56'000), false));
    CHECK_EQ(t.left(at(56'000)), 44'000);
    // At the cap nothing is due any more, whatever the deadline: no renewal can gain.
    CHECK(t.at_cap() && !t.due(at(99'000), std::nullopt) && !t.due(at(99'000), 60'000u));
    CHECK(t.next(at(99'000), std::nullopt) == LeaseStep::Handle);
    CHECK(t.next(at(99'000), 60'000u) == LeaseStep::Short);
    CHECK(!t.over(at(99'999)) && t.over(at(100'000)));
    CHECK(t.over({kWall + 100'000u, 1000u}) && t.over({kWall, 101'000u}));  // on either clock
    // A route without an end ends with the admission.
    LeaseTerm u;
    u.cap = LeaseLimit::at_wall(kWall + 100'000u, at(0));
    CHECK(u.take(std::nullopt, at(0), true));
    CHECK_EQ(u.left(at(0)), 100'000);
    CHECK(u.at_cap());
}

// [ROUTE-LEASE R2; G1402]
TEST(lease_term_pauses_after_a_renewal_without_a_gain) {
    LeaseTerm t = term_of(60'000);
    CHECK(t.next(at(56'000), std::nullopt) == LeaseStep::Renew);
    t.pause(at(56'000), /*failed=*/true);  // 4 s left: a second
    CHECK(t.next(at(56'999), std::nullopt) == LeaseStep::Handle);
    CHECK(t.next(at(56'999), 3'500u) == LeaseStep::Renew);  // it may help one whose deadline does not fit
    CHECK(t.next(at(57'000), std::nullopt) == LeaseStep::Renew);
    t.pause(at(57'000), /*failed=*/false);  // it moved nothing: another would neither
    CHECK(t.next(at(57'100), 3'500u) == LeaseStep::Short);
    CHECK(t.next(at(57'749), std::nullopt) == LeaseStep::Handle);
    CHECK(t.next(at(57'750), std::nullopt) == LeaseStep::Renew);
    // Never shorter than 100 ms.
    t.pause(at(59'900), true);
    CHECK(t.next(at(59'999), std::nullopt) == LeaseStep::Handle);
    // It counts on the monotonic clock, so a wall clock set forward does not end it.
    LeaseTerm u = term_of(60'000);
    u.pause(at(56'000), true);
    CHECK(u.next({kWall + 59'500u, 1000u + 56'500u}, std::nullopt) == LeaseStep::Handle);
    // None without an end, or once it has passed.
    LeaseTerm none;
    (void)none.take(std::nullopt, at(0), true);
    none.pause(at(0), true);
    CHECK(!none.paused);
    t.pause(at(60'000), true);
    CHECK(!t.paused);
}

// --- [ROUTE-LEASE R2] The answers of `renew_route` ---------------------------------------------------------

RouteRecordSummary record(std::optional<std::uint64_t> end, std::optional<RenewalSession> session = std::nullopt,
                          bool invocation = false) {
    RouteRecordSummary r;
    r.route_id = "route-1";
    r.state = RouteState::Ready;
    r.expires_at = end;
    r.session = session;
    r.has_invocation = invocation;
    return r;
}
RenewalContext context(bool gone = false, bool after_descriptor = false,
                       std::optional<std::uint64_t> revision = std::nullopt) {
    return {gone, after_descriptor, revision, at(0), at(100)};
}
RenewalSession continued(std::uint64_t revision, std::uint64_t end, std::uint64_t valid) {
    return {RenewalSessionOutcome::Continued, revision, end, valid};
}
const RenewalSession kNotContinued{RenewalSessionOutcome::NotContinued, 0, 0, 0};
const RenewalSession kUnconfirmed{RenewalSessionOutcome::Unconfirmed, 0, 0, 0};

void check_failed(const LeasePlan& p) {
    CHECK(p.what == LeasePlan::Do::Keep && !p.moves);
    CHECK(p.failure.has_value() && p.failure->code == ErrorCode::NotReady);
}

TEST(lease_renewal_without_a_session_keeps_the_handle) {
    auto p = detail::read_renewal(record(kWall + 60'000u), context(false, true, 7u));
    CHECK(p.what == LeasePlan::Do::Keep && p.renewed && p.moves && !p.failure);
    CHECK(p.end.has_value() && p.end->wall == kWall + 60'000u && p.end->mono == 1000u + 60'000u);
    CHECK(!p.revision.has_value() && !p.after_descriptor);
    // Its handle gone, the same renewal makes one.
    CHECK(detail::read_renewal(record(kWall + 60'000u), context(true)).what == LeasePlan::Do::Make);
    CHECK(!detail::read_renewal(record(std::nullopt), context()).end.has_value());
    RouteRecordSummary failed_route = record(kWall + 60'000u);
    failed_route.state = RouteState::Failed;
    p = detail::read_renewal(failed_route, context());
    check_failed(p);
    CHECK(!p.renewed);
}

TEST(lease_renewal_continued_moves_the_end_to_the_earliest_bound) {
    // The session's own end, the route's, and `valid_for_ms` from when the renewal was asked for.
    auto p = detail::read_renewal(record(kWall + 60'000u, continued(1, kWall + 20'000u, 50'000u)), context());
    CHECK(p.what == LeasePlan::Do::Keep && p.moves && p.end->wall == kWall + 20'000u);
    CHECK(p.revision == std::optional<std::uint64_t>(1u));
    p = detail::read_renewal(record(kWall + 10'000u, continued(1, kWall + 20'000u, 50'000u)), context());
    CHECK_EQ(p.end->wall, kWall + 10'000u);
    p = detail::read_renewal(record(kWall + 60'000u, continued(1, kWall + 20'000u, 5'000u)), context());
    CHECK_EQ(p.end->wall, kWall + 5'000u);
    CHECK_EQ(p.end->mono, 1000u + 5'000u);
    p = detail::read_renewal(record(std::nullopt, continued(1, kWall + 20'000u, kMax)), context());
    CHECK_EQ(p.end->wall, kWall + 20'000u);
    // Gone: a new handle on the continued session.
    CHECK(detail::read_renewal(record(kWall + 60'000u, continued(3, kWall + 20'000u, 50'000u)), context(true, false, 2u))
              .what == LeasePlan::Do::Make);
    // Refused: a revision that is not newer, no validity, a bound that has passed.
    check_failed(detail::read_renewal(record(kWall + 60'000u, continued(2, kWall + 20'000u, 5'000u)), context(false, false, 2u)));
    check_failed(detail::read_renewal(record(kWall + 60'000u, continued(1, kWall + 20'000u, 0u)), context()));
    check_failed(detail::read_renewal(record(kWall + 60'000u, continued(1, kWall + 100u, 5'000u)), context()));
}

TEST(lease_renewal_not_continued_makes_one_handle) {
    const RouteRecordSummary with = record(kWall + 60'000u, kNotContinued, true);
    auto p = detail::read_renewal(with, context(false, false, 4u));
    CHECK(p.what == LeasePlan::Do::Make && p.renewed && !p.moves && !p.failure);  // beside a live handle
    CHECK(p.after_descriptor && !p.revision.has_value());
    p = detail::read_renewal(with, context(true));
    CHECK(p.what == LeasePlan::Do::Make && p.moves);
    // Again, with that handle alive: kept, and it counts as failed. With it gone: another one.
    p = detail::read_renewal(with, context(false, true));
    check_failed(p);
    CHECK(p.renewed && p.after_descriptor);
    CHECK(detail::read_renewal(with, context(true, true)).what == LeasePlan::Do::Make);
    // No descriptor: there is nothing to make a handle from.
    check_failed(detail::read_renewal(record(kWall + 60'000u, kNotContinued, false), context(true)));
}

TEST(lease_renewal_unconfirmed_changes_nothing) {
    auto p = detail::read_renewal(record(kWall + 60'000u, kUnconfirmed, true), context(false, true, 4u));
    check_failed(p);
    CHECK(p.renewed && p.after_descriptor && p.revision == std::optional<std::uint64_t>(4u));
    check_failed(detail::read_renewal(record(kWall + 60'000u, kUnconfirmed, true), context(true)));
}

}  // namespace
