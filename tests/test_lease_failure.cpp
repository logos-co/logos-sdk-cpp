// tests/test_lease_failure.cpp: `RouteLease::renewal_failure` [IMPL], over the mocks of `lease_mock.hpp`. Whoever tells of a lease's state cannot take it from `renew_if_due` alone: that answers success in
// the pause after a failed renewal, and to the use that did not run the renewal.
#include "lease_mock.hpp"

#include <optional>

namespace {

using namespace lease_mock;

std::optional<ErrorCode> code_of(const RouteLease& lease) {
    const auto failure = lease.renewal_failure();
    return failure.has_value() ? std::optional<ErrorCode>(failure->code) : std::nullopt;
}

TEST(lease_tells_a_failed_renewal_until_one_succeeds) {
    Fixture f;
    RouteLease lease = f.lease();
    CHECK(!lease.renewal_failure().has_value());  // nothing was asked yet
    CHECK_EQ(f.rc.establishes.load(), 0);
    CHECK(lease.route().has_value());
    CHECK(!lease.renewal_failure().has_value());

    f.rc.renew_code = LOGOS_ERR_NOT_READY;
    f.now = kT0 + kValidity - 4000;
    CHECK(lease.route().has_value());  // the handle still fits, so this use hears of no failure
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK(code_of(lease) == ErrorCode::NotReady);
    f.now = kT0 + kValidity - 3500;
    CHECK(lease.renew_if_due().has_value());  // in the pause: success, and nothing was asked
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK(code_of(lease) == ErrorCode::NotReady);

    f.rc.renew_code = LOGOS_ERR_TRANSPORT;  // a new reason
    f.now = kT0 + kValidity - 3000;
    CHECK(code_of(lease) == ErrorCode::NotReady);  // a renewal is due again, and telling does not ask for it
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK(!lease.renew_if_due().has_value());
    CHECK_EQ(f.rc.renews.load(), 2);
    CHECK(code_of(lease) == ErrorCode::Transport);

    f.rc.renew_code = LOGOS_OK;
    f.now = kT0 + kValidity - 2000;
    CHECK(lease.renew_if_due().has_value());
    CHECK(!lease.renewal_failure().has_value());
    CHECK_EQ(f.rc.renews.load(), 3);
    CHECK_EQ(f.rc.establishes.load(), 1);
}

TEST(lease_tells_a_failed_open) {
    Fixture f;
    f.rc.establish_code = LOGOS_ERR_NOT_AUTHORISED;
    RouteLease lease = f.lease();
    CHECK(!lease.route().has_value());
    CHECK(code_of(lease) == ErrorCode::NotAuthorised);
    f.rc.establish_code = LOGOS_OK;
    CHECK(lease.route().has_value());
    CHECK(!lease.renewal_failure().has_value());
    CHECK(!RouteLease{}.renewal_failure().has_value());
}

// A closed lease tells what each use of it answers, not that all is well.
TEST(lease_tells_that_it_is_closed) {
    Fixture f;
    RouteLease lease = f.lease();
    CHECK(lease.route().has_value());
    lease.close();
    const auto use = lease.route();
    CHECK(!use.has_value() && code_of(lease) == use.error().code);
    CHECK_EQ(f.rc.renews.load(), 0);
}

}  // namespace
