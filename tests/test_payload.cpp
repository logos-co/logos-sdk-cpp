// A payload's decode step and the failure a rejection answers (INTERFACE §4.4, §4.5, §4.5.1), as the
// kit's `decodePayload` and `toFailure`.
#include <logos/sdk/gen/logos_common.hpp>
#include <logos/sdk/payload.hpp>
#include <logos/sdk/schema.hpp>

#include "check.hpp"
#include "hex.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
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

// [DECISIONS G1074] (A429-SC-03 item 1) An unknown map key enters the failure path only as valid UTF-8
// text without U+0000; any other key stops the path at the map that holds it, as a marked payload's
// does (G278). At the top-level map that path is empty, and the detail still has it: `"path": []`.
// The request and the detail bytes are the Rust SDK's (sec-a-g1074-vectors), which every SDK writes alike.
TEST(an_unknown_key_enters_the_path_only_as_text) {
    namespace cbor = sdk::cbor;
    const sdk::schema::At at = sdk::schema::declaration(sdk::gen::doc_logos::document, "logos.invalid_params_detail");
    CHECK(at.doc != nullptr);
    const std::uint8_t not_utf8[2] = {0xc3, 0x28};
    const std::uint8_t zz[2] = {0x7a, 0x7a};
    struct Key {
        const char* what;
        cbor::Value key;
        const char* detail;  // hex
    };
    const char* const empty = "a26470617468" "80" "66726561736f6e" "6f736368656d612d6d69736d61746368";
    const char* const with_zz = "a26470617468" "81627a7a" "66726561736f6e" "6f736368656d612d6d69736d61746368";
    const Key keys[] = {
        {"text", cbor::Value::text("zz"), with_zz},
        {"text with U+0000", cbor::Value::text(std::string_view("z\0", 2)), empty},
        {"text that is not UTF-8", cbor::Value::text_bytes(not_utf8, false), empty},
        {"0", cbor::Value::uint(0), empty},
        {"-1", cbor::Value::nint(0), empty},
        {"h'7a7a'", cbor::Value::bytes(std::span<const std::uint8_t>(zz)), empty},
        {"false", cbor::Value::boolean(false), empty},
        {"[[]]", cbor::Value::array({cbor::Value::array({})}), empty},
        {"{}", cbor::Value::map({}), empty},
    };
    for (const Key& k : keys) {
        // {"reason": "schema-mismatch", <key>: 0}
        std::vector<cbor::Entry> es;
        es.push_back(cbor::Entry{cbor::Value::text("reason"), cbor::Value::text("schema-mismatch")});
        es.push_back(cbor::Entry{k.key, cbor::Value::uint(0)});
        auto v = sdk::decode_payload(cbor::encode(cbor::Value::map(std::move(es))));
        CHECK(v.has_value());
        if (!v) continue;
        for (const bool marked : {false, true}) {
            std::vector<cbor::Value> path;
            CHECK(!sdk::schema::validate(at, *v, path, marked));
            const std::string want = marked ? empty : k.detail;
            const std::string got = test::hex(sdk::invalid_params_detail(InvalidParamsReason::SchemaMismatch, path));
            if (got != want) std::printf("     an unknown key %s%s\n", k.what, marked ? ", marked" : "");
            CHECK_EQ(got, want);
        }
    }
}
