// A payload's decode step and the failure a rejection answers (INTERFACE §4.4, §4.5, §4.5.1), as the
// kit's `decodePayload` and `toFailure`.
#include <logos/sdk/payload.hpp>

#include "check.hpp"
#include "hex.hpp"

#include <string>
#include <vector>

namespace sdk = logos::sdk;
using sdk::ErrorCode;
using sdk::InvalidParamsReason;

namespace {

std::string nested(int levels) {
    std::string h;
    for (int i = 0; i < levels - 1; ++i) h += "81";
    return h + "80";
}

}  // namespace

TEST(invalid_text_decodes_for_the_schema_check) {
    auto r = sdk::decode_payload(test::unhex("a1616162c328"));
    CHECK(r.has_value());
    if (r) {
        const sdk::cbor::Value* t = r->find("a");
        CHECK(t != nullptr && !t->valid_utf8());
    }
}

TEST(decode_verdicts_map_to_reasons) {
    auto m = sdk::decode_payload(test::unhex("8201"));
    CHECK(!m.has_value());
    if (!m) {
        CHECK(m.error().code == ErrorCode::InvalidParams);
        CHECK(m.error().reason == InvalidParamsReason::MalformedCbor);
        const sdk::Failure f = sdk::to_failure(m.error());
        CHECK(f.code == ErrorCode::InvalidParams && !f.message.has_value());
        CHECK(f.detail == sdk::invalid_params_detail(InvalidParamsReason::MalformedCbor));
        CHECK(sdk::failure_problem(f) == nullptr);
    }
    auto n = sdk::decode_payload(test::unhex("a2616201616101"));
    CHECK(!n.has_value());
    if (!n) {
        CHECK(n.error().reason == InvalidParamsReason::NonDeterministicCbor);
        const sdk::Failure f = sdk::to_failure(n.error());
        CHECK(f.detail == sdk::invalid_params_detail(InvalidParamsReason::NonDeterministicCbor));
    }
}

TEST(past_the_depth_limit_there_is_no_detail) {
    auto d = sdk::decode_payload(test::unhex(nested(1025)));
    CHECK(!d.has_value());
    if (!d) {
        CHECK(!d.error().reason.has_value());
        const sdk::Failure f = sdk::to_failure(d.error());
        CHECK(f.code == ErrorCode::InvalidParams && f.detail.empty());
    }
    CHECK(sdk::decode_payload(test::unhex(nested(1024))).has_value());
}

TEST(a_limit_below_128_is_raised_to_128) {
    CHECK(sdk::decode_payload(test::unhex(nested(128)), ErrorCode::InvalidParams, 10).has_value());
    CHECK(!sdk::decode_payload(test::unhex(nested(129)), ErrorCode::InvalidParams, 10).has_value());
    CHECK(!sdk::decode_payload(test::unhex(nested(201)), ErrorCode::InvalidParams, 200).has_value());
    CHECK(sdk::decode_payload(test::unhex(nested(200)), ErrorCode::InvalidParams, 200).has_value());
}

TEST(a_result_that_is_not_cbor_is_a_module_error) {
    auto r = sdk::decode_payload(test::unhex("ff"), ErrorCode::Module);
    CHECK(!r.has_value());
    if (!r) {
        const sdk::Failure f = sdk::to_failure(r.error());
        CHECK(f.code == ErrorCode::Module && f.detail.empty());
    }
}

TEST(schema_mismatches_name_their_path) {
    sdk::PayloadError e;
    e.reason = InvalidParamsReason::SchemaMismatch;
    e.path = {sdk::PathSegment::of_key("items"), sdk::PathSegment::of_index(3)};
    sdk::Failure f = sdk::to_failure(e);
    CHECK(f.detail == sdk::invalid_params_detail(InvalidParamsReason::SchemaMismatch, e.path));
    // The value itself: an empty path, written as such.
    e.path.clear();
    f = sdk::to_failure(e);
    CHECK_EQ(test::hex(f.detail), std::string("a2647061746880" "66726561736f6e" "6f736368656d612d6d69736d61746368"));
    e.reason = InvalidParamsReason::ConfigurationSchemaMismatch;
    f = sdk::to_failure(e);
    CHECK(!f.detail.empty() && sdk::detail_problem(ErrorCode::InvalidParams, f.detail) == nullptr);
}
