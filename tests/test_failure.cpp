// Failures and diagnostics (INTERFACE §2.7, §5.1; I71): normalization, the 512-byte cut at a UTF-8
// boundary, the statuses that become MODULE_ERROR without diagnostics, detail and its check, the
// per-thread storage and its lifetime, and copies out of a returned result.
#include <logos/sdk/failure.hpp>

#include "check.hpp"
#include "hex.hpp"

#include <cstring>
#include <string>
#include <thread>

namespace sdk = logos::sdk;
using sdk::ErrorCode;
using sdk::Failure;
using sdk::InvalidParamsReason;

namespace {

std::string msg(const logos_result_t& r) { return r.message == nullptr ? std::string("(null)") : std::string(r.message); }
std::string det(const logos_result_t& r) { return r.detail == nullptr ? std::string("(null)") : test::hex(sdk::bytes_view(r.detail, r.detail_len)); }

}  // namespace

TEST(a_valid_failure_passes_through) {
    sdk::clear_last_failure();
    const logos_result_t r = sdk::failure_result(Failure(ErrorCode::NotReady, "not yet"));
    CHECK_EQ(static_cast<int>(r.code), LOGOS_ERR_NOT_READY);
    CHECK_EQ(msg(r), std::string("not yet"));
    CHECK(r.detail == nullptr && r.detail_len == 0);
    const logos_result_t bare = sdk::failure_result(Failure(ErrorCode::Timeout));
    CHECK_EQ(static_cast<int>(bare.code), LOGOS_ERR_TIMEOUT);
    CHECK(bare.message == nullptr);
}

TEST(messages_are_cut_at_512_on_a_boundary) {
    // 510 ASCII bytes then a 3-byte character: 513 bytes, cut back to 510.
    std::string m(510, 'x');
    m += "\xe2\x82\xac";
    const logos_result_t r = sdk::failure_result(Failure(ErrorCode::Module, m));
    CHECK_EQ(std::strlen(r.message), std::size_t{510});
    // Exactly 512 stays whole.
    std::string m512(509, 'y');
    m512 += "\xe2\x82\xac";
    const logos_result_t r2 = sdk::failure_result(Failure(ErrorCode::Module, m512));
    CHECK_EQ(std::strlen(r2.message), std::size_t{512});
    // A long message of 4-byte characters stays valid UTF-8 at the cut.
    std::string emoji;
    for (int i = 0; i < 200; ++i) emoji += "\xf0\x9f\x98\x80";
    const logos_result_t r3 = sdk::failure_result(Failure(ErrorCode::Module, emoji));
    CHECK_EQ(std::strlen(r3.message), std::size_t{512});
    CHECK(sdk::is_valid_utf8(std::string_view(r3.message)));
}

TEST(invalid_statuses_become_module_error_without_diagnostics) {
    // Code OK, an unallocated code, a NUL, invalid UTF-8, detail its code does not allow, bad detail.
    const Failure cases[] = {
        Failure(ErrorCode::Ok, "fine?"),
        Failure(static_cast<ErrorCode>(42), "forty-two"),
        Failure(ErrorCode::NotReady, std::string("a\0b", 3)),
        Failure(ErrorCode::NotReady, "bad \xc3\x28 text"),
        Failure(ErrorCode::Module, "with detail", sdk::invalid_params_detail(InvalidParamsReason::MalformedCbor)),
        Failure(ErrorCode::InvalidParams, "junk detail", std::vector<std::uint8_t>{0xff}),
        Failure(ErrorCode::InvalidParams, "long detail", std::vector<std::uint8_t>(4097, 0xa0)),
    };
    for (const Failure& f : cases) {
        const logos_result_t r = sdk::failure_result(f);
        CHECK_EQ(static_cast<int>(r.code), LOGOS_ERR_MODULE);
        CHECK(r.message == nullptr);
        CHECK(r.detail == nullptr && r.detail_len == 0);
    }
}

TEST(invalid_params_detail_bytes) {
    // {"reason": "schema-mismatch"} and, with a path, "path" sorts first (0x64 < 0x66).
    CHECK_EQ(test::hex(sdk::invalid_params_detail(InvalidParamsReason::SchemaMismatch)),
             std::string("a166726561736f6e6f736368656d612d6d69736d61746368"));
    const std::vector<sdk::PathSegment> path = {sdk::PathSegment::of_key("items"), sdk::PathSegment::of_index(3)};
    CHECK_EQ(test::hex(sdk::invalid_params_detail(InvalidParamsReason::SchemaMismatch, path)),
             std::string("a264706174688265697465"
                         "6d730366726561736f6e6f736368656d612d6d69736d61746368"));
    for (InvalidParamsReason r : {InvalidParamsReason::MalformedCbor, InvalidParamsReason::NonDeterministicCbor,
                                  InvalidParamsReason::SchemaMismatch, InvalidParamsReason::ConfigurationSchemaMismatch}) {
        const auto d = sdk::invalid_params_detail(r);
        CHECK(sdk::detail_problem(ErrorCode::InvalidParams, d) == nullptr);
    }
}

TEST(an_empty_detail_is_no_detail) {
    const logos_result_t r = sdk::failure_result(Failure(ErrorCode::InvalidParams, "no detail", std::vector<std::uint8_t>{}));
    CHECK_EQ(static_cast<int>(r.code), LOGOS_ERR_INVALID_PARAMS);
    CHECK_EQ(msg(r), std::string("no detail"));
    CHECK(r.detail == nullptr && r.detail_len == 0);
}

TEST(a_path_past_4096_bytes_is_left_out) {
    std::vector<sdk::PathSegment> path;
    for (int i = 0; i < 200; ++i) path.push_back(sdk::PathSegment::of_key(std::string(40, 'k')));
    const auto d = sdk::invalid_params_detail(InvalidParamsReason::SchemaMismatch, path);
    CHECK_EQ(d, sdk::invalid_params_detail(InvalidParamsReason::SchemaMismatch));
}

TEST(the_detail_check) {
    auto check = [](const char* hex_in) { return sdk::detail_problem(ErrorCode::InvalidParams, test::unhex(hex_in)) == nullptr; };
    CHECK(check("a166726561736f6e6e6d616c666f726d65642d63626f72"));        // {"reason": "malformed-cbor"}
    CHECK(check("a2647061746880"
                "66726561736f6e6e6d616c666f726d65642d63626f72"));          // with an empty path
    CHECK(!check("a0"));                                                      // no reason
    CHECK(!check("a166726561736f6e63626164"));                               // an unknown reason
    CHECK(!check("a2617801"
                 "66726561736f6e6e6d616c666f726d65642d63626f72"));          // an extra key
    CHECK(!check("a26470617468816000"
                 "66726561736f6e6e6d616c666f726d65642d63626f72"));          // trailing garbage: not one value
    CHECK(!check("a2647061746881620061"
                 "66726561736f6e6e6d616c666f726d65642d63626f72"));          // U+0000 in a tstr segment
    CHECK(!check("a2647061746881f5"
                 "66726561736f6e6e6d616c666f726d65642d63626f72"));          // a segment that is neither
    CHECK(!check("a26470617468812066726561736f6e6e6d616c666f726d65642d63626f72"));  // a negative index
    CHECK(check("a2647061746882616100"
                "66726561736f6e6e6d616c666f726d65642d63626f72"));          // ["a", 0]
}

TEST(the_last_failure_lives_until_the_next_entry) {
    const logos_result_t r = sdk::failure_result(Failure(ErrorCode::Module, "kept"));
    CHECK_EQ(msg(r), std::string("kept"));
    sdk::clear_last_failure();
    // The storage is wiped, not only forgotten (G276).
    CHECK_EQ(r.message[0], '\0');
}

TEST(diagnostics_are_per_thread) {
    sdk::clear_last_failure();
    const logos_result_t mine = sdk::failure_result(
        sdk::invalid_params(InvalidParamsReason::SchemaMismatch, "mine"));
    std::string theirs;
    std::thread t([&] {
        const logos_result_t r = sdk::failure_result(Failure(ErrorCode::Timeout, "theirs"));
        theirs = msg(r);
        sdk::clear_last_failure();
    });
    t.join();
    CHECK_EQ(theirs, std::string("theirs"));
    CHECK_EQ(msg(mine), std::string("mine"));
    CHECK_EQ(det(mine), test::hex(sdk::invalid_params_detail(InvalidParamsReason::SchemaMismatch)));
}

TEST(text_result_writes_without_allocating) {
    const logos_result_t r = sdk::text_result(ErrorCode::Module, {"panic in `", "snapshot", "`"});
    CHECK_EQ(msg(r), std::string("panic in `snapshot`"));
    std::string big(600, 'q');
    const logos_result_t r2 = sdk::text_result(ErrorCode::Module, {std::string(511, 'p'), "\xe2\x82\xac", big});
    CHECK_EQ(std::strlen(r2.message), std::size_t{511});
    const logos_result_t r3 = sdk::text_result(ErrorCode::Module, {"bad \xc3\x28"});
    CHECK(r3.message == nullptr && static_cast<int>(r3.code) == LOGOS_ERR_MODULE);
    const logos_result_t r4 = sdk::text_result(ErrorCode::Ok, {"x"});
    CHECK(r4.message == nullptr && static_cast<int>(r4.code) == LOGOS_ERR_MODULE);
}

TEST(copies_out_of_a_returned_result) {
    const auto detail = sdk::invalid_params_detail(InvalidParamsReason::MalformedCbor);
    const logos_result_t r{LOGOS_ERR_INVALID_PARAMS, "copied", detail.data(), detail.size()};
    const Failure f = Failure::from_result(r);
    CHECK(f.code == ErrorCode::InvalidParams);
    CHECK(f.message.has_value() && *f.message == "copied");
    CHECK(f.detail == detail);
    // A message past the limit is cut, a detail past the limit dropped.
    std::string long_m(700, 'm');
    std::vector<std::uint8_t> long_d(5000, 1);
    const Failure g = Failure::from_result(logos_result_t{LOGOS_ERR_MODULE, long_m.c_str(), long_d.data(), long_d.size()});
    CHECK(g.message.has_value() && g.message->size() == 512);
    CHECK(g.detail.empty());
}

TEST(a_moved_from_failure_is_wiped) {
    Failure a(ErrorCode::Module, "short");  // within the short-string buffer
    Failure b(std::move(a));
    CHECK(!a.message.has_value());
    CHECK(b.message.has_value() && *b.message == "short");
    Failure c;
    c = std::move(b);
    CHECK(!b.message.has_value());
    CHECK(c.message.has_value() && *c.message == "short");
}

TEST(error_code_names) {
    CHECK_EQ(sdk::name(ErrorCode::Module), std::string_view("MODULE_ERROR"));
    CHECK_EQ(sdk::name(ErrorCode::Transport), std::string_view("TRANSPORT_ERROR"));
    CHECK_EQ(sdk::name(ErrorCode::Cancelled), std::string_view("CANCELLED"));
    CHECK(sdk::name(static_cast<ErrorCode>(10)).empty());
    CHECK(sdk::is_allocated(9) && !sdk::is_allocated(10) && !sdk::is_allocated(-1));
    CHECK(sdk::to_c(ErrorCode::NotReady) == LOGOS_ERR_NOT_READY);
    CHECK(sdk::from_c(LOGOS_ERR_TIMEOUT) == ErrorCode::Timeout);
    const logos_result_t ok = sdk::ok_result();
    CHECK(ok.code == LOGOS_OK && ok.message == nullptr && ok.detail == nullptr && ok.detail_len == 0);
    CHECK(sdk::bytes_view(nullptr, 0).empty());
    CHECK(sdk::text_view(logos_utf8_view_t{nullptr, 0}).empty());
}
