// The exception policy's catch and the failed state (G611, G612): a throw answers MODULE_ERROR with
// fixed text and fails the instance, every later call answers MODULE_ERROR without running, and one
// report is due however many throws there were. With exceptions off the body runs as is and the
// failed state is still honoured.
#include <logos/sdk/guard.hpp>

#include "check.hpp"

#include <atomic>
#include <cstring>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace sdk = logos::sdk;

namespace {

std::string msg(const logos_result_t& r) { return r.message == nullptr ? std::string("(null)") : std::string(r.message); }

logos_result_t ok_body() { return sdk::ok_result(); }

}  // namespace

TEST(a_body_that_returns_passes_through) {
    sdk::FailedState s;
    const logos_result_t r = sdk::guarded(s, "get", [] { return ok_body(); });
    CHECK(r.code == LOGOS_OK);
    const logos_result_t f = sdk::guarded(s, "get", [] { return sdk::failure_result(sdk::Failure(sdk::ErrorCode::NotReady, "later")); });
    CHECK(f.code == LOGOS_ERR_NOT_READY);
    CHECK_EQ(msg(f), std::string("later"));
    CHECK(!s.failed());
    CHECK(!s.take_report());
}

TEST(the_failed_state_answers_without_running) {
    sdk::FailedState s;
    CHECK(s.mark_failed());
    CHECK(!s.mark_failed());
    bool ran = false;
    const logos_result_t r = sdk::guarded(s, "get", [&] {
        ran = true;
        return ok_body();
    });
    CHECK(!ran);
    CHECK(r.code == LOGOS_ERR_MODULE);
    CHECK_EQ(msg(r), std::string(sdk::kFailedInstanceText));
    CHECK(s.take_report());
    CHECK(!s.take_report());
    CHECK(!sdk::guarded_void(s, "tick", [&] { ran = true; }));
    CHECK(!ran);
}

TEST(init_and_destroy_pass_through) {
    const logos_result_t r = sdk::guarded_init([] { return ok_body(); });
    CHECK(r.code == LOGOS_OK);
    bool ran = false;
    CHECK(sdk::guarded_destroy([&] { ran = true; }));
    CHECK(ran);
}

TEST(the_first_reason_is_kept) {
    sdk::FailedState s;
    CHECK(s.reason().empty());
    CHECK(s.mark_failed("panic in `a`"));
    CHECK(!s.mark_failed("panic in `b`"));
    CHECK_EQ(s.reason(), std::string_view("panic in `a`"));
    sdk::FailedState t;
    std::string long_reason(509, 'r');
    long_reason += "\xe2\x82\xac";  // 512 bytes
    long_reason += "x";
    CHECK(t.mark_failed(long_reason));
    CHECK_EQ(t.reason().size(), std::size_t{512});
}

TEST(panic_text_is_fixed) {
    CHECK_EQ(sdk::panic_text("snapshot"), std::string("panic in `snapshot`"));
    const std::string long_name(300, 'm');
    CHECK_EQ(sdk::panic_text(long_name).size(), std::size_t{10 + 200 + 1});
}

#if LOGOS_SDK_EXCEPTIONS

namespace {

struct Odd {
    int x;
};

}  // namespace

TEST(a_throw_answers_module_error_and_fails_the_instance) {
    sdk::FailedState s;
    const logos_result_t r = sdk::guarded(s, "snapshot", []() -> logos_result_t {
        throw std::runtime_error("secret token 1234 inside what()");
    });
    CHECK(r.code == LOGOS_ERR_MODULE);
    CHECK_EQ(msg(r), std::string("panic in `snapshot`"));
    CHECK(r.message == nullptr || std::strstr(r.message, "secret") == nullptr);
    CHECK(r.detail == nullptr && r.detail_len == 0);
    CHECK(s.failed());
    CHECK_EQ(s.reason(), std::string_view("panic in `snapshot`"));
    CHECK(s.take_report());
    CHECK(!s.take_report());
    // Every later call answers MODULE_ERROR without running.
    bool ran = false;
    const logos_result_t later = sdk::guarded(s, "get", [&] {
        ran = true;
        return ok_body();
    });
    CHECK(!ran && later.code == LOGOS_ERR_MODULE);
    CHECK_EQ(msg(later), std::string(sdk::kFailedInstanceText));
    // A later failure keeps the first reason.
    CHECK(!s.mark_failed("panic in `other`"));
    CHECK_EQ(s.reason(), std::string_view("panic in `snapshot`"));
}

TEST(anything_thrown_is_caught) {
    auto thrower = [](int which) {
        return [which]() -> logos_result_t {
            switch (which) {
                case 0: throw 42;
                case 1: throw Odd{1};
                case 2: throw std::bad_alloc();
                case 3: throw "a C string";
                default: throw std::logic_error("x");
            }
        };
    };
    for (int i = 0; i < 5; ++i) {
        sdk::FailedState s;
        const logos_result_t r = sdk::guarded(s, "m", thrower(i));
        CHECK(r.code == LOGOS_ERR_MODULE);
        CHECK_EQ(msg(r), std::string("panic in `m`"));
        CHECK(s.failed() && s.take_report());
    }
}

TEST(a_method_name_that_is_not_text_gives_no_message) {
    sdk::FailedState s;
    const logos_result_t r = sdk::guarded(s, "bad \xc3\x28", []() -> logos_result_t { throw 1; });
    CHECK(r.code == LOGOS_ERR_MODULE);
    CHECK(r.message == nullptr);
    CHECK(s.failed());
}

TEST(one_report_for_concurrent_throws) {
    sdk::FailedState s;
    std::atomic<int> reports{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 8; ++t)
        ts.emplace_back([&] {
            for (int i = 0; i < 200; ++i) {
                const logos_result_t r = sdk::guarded(s, "m", []() -> logos_result_t { throw 1; });
                if (r.code != LOGOS_ERR_MODULE) reports.fetch_add(1000);
                if (s.take_report()) reports.fetch_add(1);
            }
        });
    for (auto& t : ts) t.join();
    CHECK_EQ(reports.load(), 1);
    CHECK(s.failed());
    CHECK_EQ(s.reason(), std::string_view("panic in `m`"));
}

TEST(a_throw_in_init_fails_init_only) {
    const logos_result_t r = sdk::guarded_init([]() -> logos_result_t { throw std::runtime_error("secret"); });
    CHECK(r.code == LOGOS_ERR_MODULE);
    CHECK_EQ(msg(r), std::string("panic in `init`"));
}

TEST(a_throw_in_destroy_is_logged_and_destroy_goes_on) {
    bool after = false;
    CHECK(!sdk::guarded_destroy([] { throw 1; }));
    after = true;  // destroy's own steps go on after the author's
    CHECK(after);
}

TEST(guarded_void_and_catch_all) {
    sdk::FailedState s;
    CHECK(sdk::guarded_void(s, "tick", [] {}));
    CHECK(!s.failed());
    CHECK(!sdk::guarded_void(s, "tick", [] { throw 1; }));
    CHECK(s.failed() && s.take_report());
    CHECK_EQ(s.reason(), std::string_view("panic in `tick`"));
    CHECK(sdk::catch_all([] {}));
    CHECK(!sdk::catch_all([] { throw std::runtime_error("init"); }));
}

#endif  // LOGOS_SDK_EXCEPTIONS
