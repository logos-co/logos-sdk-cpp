// The codec's unit cases (stepSDK-plan.md §6.4): heads, round trips, each verdict with its offset,
// the kept-invalid-UTF-8 path, the prohibited values, the depth limit and U+0000. The oracle's vectors
// are `oracle.cpp`'s; the differential run against the Nim kit's decoder is `diff_verdict.cpp`'s.
#include <logos/sdk/cbor.hpp>

#include "check.hpp"
#include "hex.hpp"
#include "secret_scan.hpp"

#include <cstdio>
#include <new>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace cbor = logos::sdk::cbor;
using cbor::Kind;
using cbor::Value;

namespace {

std::string verdict(const std::string& hex_in, const cbor::DecodeOptions& o = {}) {
    const auto d = test::unhex(hex_in);
    auto r = cbor::decode(d, o);
    if (r) return "ok";
    return std::string(cbor::name(r.error().kind)) + "@" + std::to_string(r.error().offset);
}

std::string enc(const Value& v) { return test::hex(cbor::encode(v)); }

}  // namespace

TEST(heads_are_shortest) {
    CHECK_EQ(enc(Value::uint(0)), std::string("00"));
    CHECK_EQ(enc(Value::uint(23)), std::string("17"));
    CHECK_EQ(enc(Value::uint(24)), std::string("1818"));
    CHECK_EQ(enc(Value::uint(255)), std::string("18ff"));
    CHECK_EQ(enc(Value::uint(256)), std::string("190100"));
    CHECK_EQ(enc(Value::uint(65535)), std::string("19ffff"));
    CHECK_EQ(enc(Value::uint(65536)), std::string("1a00010000"));
    CHECK_EQ(enc(Value::uint(0xffffffffull)), std::string("1affffffff"));
    CHECK_EQ(enc(Value::uint(0x100000000ull)), std::string("1b0000000100000000"));
    CHECK_EQ(enc(Value::uint(~0ull)), std::string("1bffffffffffffffff"));
    CHECK_EQ(enc(Value::nint(0)), std::string("20"));  // -1
    CHECK_EQ(enc(Value::nint(~0ull)), std::string("3bffffffffffffffff"));
    CHECK_EQ(enc(Value::boolean(false)), std::string("f4"));
    CHECK_EQ(enc(Value::boolean(true)), std::string("f5"));
    CHECK_EQ(enc(Value::text("")), std::string("60"));
    CHECK_EQ(enc(Value::text("a")), std::string("6161"));
    CHECK_EQ(enc(Value::bytes(std::vector<std::uint8_t>{1, 2})), std::string("420102"));
    CHECK_EQ(enc(Value::array({})), std::string("80"));
    CHECK_EQ(enc(Value::map({})), std::string("a0"));
}

TEST(maps_encode_in_encoded_key_order) {
    // INTERFACE §4.4 item 1: bytewise order of the encoded keys, no length-first sort.
    std::vector<cbor::Entry> e;
    e.push_back({Value::text("reason"), Value::uint(1)});
    e.push_back({Value::text("path"), Value::uint(2)});
    e.push_back({Value::uint(10), Value::uint(3)});
    e.push_back({Value::text("b"), Value::uint(4)});
    // 0a < 6162 ("b") < 6470617468 ("path") < 66726561736f6e ("reason")
    CHECK_EQ(enc(Value::map(std::move(e))), std::string("a40a0361620464706174680266726561736f6e01"));
}

TEST(round_trips) {
    const char* samples[] = {
        "00", "1818", "3bffffffffffffffff", "f4", "f5", "40", "60", "80", "a0",
        "83010203", "a26161016162820203", "a1a0a0", "8180", "a1616180",
        "7f",  // not ok: indefinite text, checked below
    };
    for (const char* s : samples) {
        const auto d = test::unhex(s);
        auto r = cbor::decode(d);
        if (std::string(s) == "7f") {
            CHECK(!r);
            continue;
        }
        CHECK(r.has_value());
        if (r) CHECK_EQ(test::hex(cbor::encode(*r)), std::string(s));
    }
}

TEST(values_decode_to_their_kinds) {
    auto r = cbor::decode(test::unhex("a2616101616282f4f5"));
    CHECK(r.has_value());
    if (!r) return;
    const Value& v = *r;
    CHECK(v.is(Kind::Map));
    CHECK_EQ(v.entries().size(), std::size_t{2});
    const Value* a = v.find("a");
    CHECK(a != nullptr && a->is(Kind::Uint) && a->arg() == 1);
    const Value* b = v.find("b");
    CHECK(b != nullptr && b->is(Kind::Array) && b->items().size() == 2);
    if (b && b->items().size() == 2) {
        CHECK(b->items()[0].is(Kind::Bool) && !b->items()[0].as_bool());
        CHECK(b->items()[1].is(Kind::Bool) && b->items()[1].as_bool());
    }
    CHECK(v.find("c") == nullptr);
    CHECK(v == *cbor::decode(test::unhex("a2616101616282f4f5")));
}

TEST(verdicts_and_offsets) {
    // Well-formedness first, wherever the item is (pass 1).
    CHECK_EQ(verdict(""), std::string("malformed-cbor@0"));
    CHECK_EQ(verdict("18"), std::string("malformed-cbor@0"));
    CHECK_EQ(verdict("1c"), std::string("malformed-cbor@0"));     // reserved additional information
    CHECK_EQ(verdict("8201"), std::string("malformed-cbor@0"));   // truncated container
    CHECK_EQ(verdict("0000"), std::string("malformed-cbor@1"));   // trailing bytes
    CHECK_EQ(verdict("8118"), std::string("malformed-cbor@1"));
    CHECK_EQ(verdict("ff"), std::string("malformed-cbor@0"));     // unexpected break
    CHECK_EQ(verdict("f818"), std::string("malformed-cbor@0"));   // two-byte simple value below 32
    CHECK_EQ(verdict("5f4100ff"), std::string("non-deterministic-cbor@0"));  // well-formed, indefinite
    CHECK_EQ(verdict("5f6100ff"), std::string("malformed-cbor@1"));  // a text chunk in a byte string
    CHECK_EQ(verdict("bf01ff"), std::string("malformed-cbor@2"));    // a key and no value
    CHECK_EQ(verdict("9f"), std::string("malformed-cbor@1"));
    CHECK_EQ(verdict("c0ff"), std::string("malformed-cbor@1"));      // a break after a tag
    // Then the deterministic rules (pass 2).
    CHECK_EQ(verdict("1801"), std::string("non-deterministic-cbor@0"));
    CHECK_EQ(verdict("820018ff"), std::string("ok"));
    CHECK_EQ(verdict("82001801"), std::string("non-deterministic-cbor@2"));
    CHECK_EQ(verdict("a2616201616101"), std::string("non-deterministic-cbor@4"));  // out of order
    CHECK_EQ(verdict("a2616101616101"), std::string("non-deterministic-cbor@4"));  // duplicate
    CHECK_EQ(verdict("f6"), std::string("non-deterministic-cbor@0"));
    CHECK_EQ(verdict("f93c00"), std::string("non-deterministic-cbor@0"));
    CHECK_EQ(verdict("c100"), std::string("non-deterministic-cbor@0"));
    CHECK_EQ(verdict("62c328"), std::string("invalid-utf8@0"));
    CHECK_EQ(verdict("8162c328"), std::string("invalid-utf8@1"));
}

TEST(invalid_utf8_kept_for_the_validator) {
    cbor::DecodeOptions keep;
    keep.keep_invalid_utf8 = true;
    const auto d = test::unhex("a1616162c328");
    CHECK(!cbor::decode(d));
    auto r = cbor::decode(d, keep);
    CHECK(r.has_value());
    if (!r) return;
    const Value* t = r->find("a");
    CHECK(t != nullptr && t->is(Kind::Text) && !t->valid_utf8());
    CHECK_EQ(test::hex(cbor::encode(*r)), std::string("a1616162c328"));
}

TEST(prohibited_values_in_five_wrappings) {
    // test_cbor.nim's own cases, as spike 3 ran them: each alone, nested, doubly nested, as a map
    // value and as a map key.
    for (const char* item : {"c000", "d81800", "f6", "f7", "f0", "f820"}) {
        const std::string it(item);
        for (const std::string& w : {it, "81" + it, "8181" + it, "a16161" + it, "a1" + it + "00"}) {
            const std::string v = verdict(w);
            CHECK(v.rfind("non-deterministic-cbor@", 0) == 0);
        }
    }
}

TEST(depth_limit) {
    // [G59] 1024 nested arrays decode, 1025 do not; the floor of 128 likewise.
    std::string d1024(1023 * 2, '0'), d1025(1024 * 2, '0');
    for (std::size_t i = 0; i < 1023; ++i) d1024.replace(2 * i, 2, "81");
    d1024 += "80";
    for (std::size_t i = 0; i < 1024; ++i) d1025.replace(2 * i, 2, "81");
    d1025 += "80";
    CHECK_EQ(verdict(d1024), std::string("ok"));
    CHECK_EQ(verdict(d1025), std::string("too-deep@1024"));
    cbor::DecodeOptions floor;
    floor.max_depth = cbor::kMinMaxDepth;
    CHECK_EQ(verdict(d1024, floor), std::string("too-deep@128"));
    // Indefinite containers count the same, and are caught before pass 2.
    std::string i129;
    for (int i = 0; i < 129; ++i) i129 += "9f";
    for (int i = 0; i < 129; ++i) i129 += "ff";
    CHECK_EQ(verdict(i129, floor), std::string("too-deep@128"));
    CHECK_EQ(verdict(i129), std::string("non-deterministic-cbor@0"));
    // Scalars and byte-string contents add no depth.
    std::string m128;
    for (int i = 0; i < 127; ++i) m128 += "81";
    m128 += "4100";
    CHECK_EQ(verdict(m128, floor), std::string("ok"));
}

TEST(nul_is_kept_at_the_codec) {
    // U+0000 is valid UTF-8; the validator refuses it in a tstr (INTERFACE l.476).
    auto r = cbor::decode(test::unhex("6100"));
    CHECK(r.has_value());
    if (r) CHECK(r->valid_utf8() && r->data().size() == 1 && r->data()[0] == 0);
}

TEST(huge_counts_are_refused_before_allocation) {
    // A head promising more than the input holds is malformed in pass 1, so no capacity is reserved.
    CHECK_EQ(verdict("9bffffffffffffffff"), std::string("malformed-cbor@0"));
    CHECK_EQ(verdict("bb7fffffffffffffff"), std::string("malformed-cbor@0"));
    CHECK_EQ(verdict("bbffffffffffffffff"), std::string("malformed-cbor@0"));
    CHECK_EQ(verdict("5bffffffffffffffff"), std::string("malformed-cbor@0"));
}

TEST(wipe_empties_a_tree) {
    auto r = cbor::decode(test::unhex("a2616143010203616282436162636161"));
    CHECK(r.has_value());
    if (!r) return;
    Value v = std::move(*r);
    wipe(v);
    CHECK(v.entries().empty());
    CHECK(v.data().empty());
}

#if LOGOS_SDK_EXCEPTIONS
// Each `new` of a decode, of the tree's erasing and of its destructor throws in turn. The last two make a list of
// the nested values they have still to visit, and reach every one without it.
TEST(a_nested_tree_is_erased_and_dropped_without_memory) {
    const std::string secret = secret_scan::long_secret();
    const std::vector<Value> inner = {Value::text(secret), Value::array({Value::text(secret)})};
    const std::vector<std::uint8_t> bytes = cbor::encode(
        Value::array({Value::array(inner), Value::map({{Value::text("k"), Value::array(inner)}}), Value::text(secret)}));
    for (const bool erase : {true, false}) {
        bool failed = true;
        int n = 1;
        for (; n < 200 && failed; ++n) {
            secret_scan::start();
            secret_scan::fail_new(n);
            bool erased = erase;
            try {
                auto v = cbor::decode(bytes);
                CHECK(v.has_value());
                if (erase) v->wipe_tree();
            } catch (const std::bad_alloc&) {
                erased = true;  // what a decode that throws had built
            }
            failed = secret_scan::fail_new(0) == 0;
            const int left = secret_scan::stop();
            if (erased) CHECK_EQ(left, 0);
        }
        CHECK(!failed);
        CHECK(n > 10);
    }
}
#endif

// [SPEC INTERFACE §1.4.1, G276] (A429-SC-09) The encoder's own growth leaves no copy of what it has written: for an
// array of texts, which reach the output through the text's path, and for a map, whose entries are encoded apart and
// then appended. Each secret text is followed by a longer one, so the output grows while it holds the secret.
TEST(encode_growth_leaves_no_copy) {
    const std::string secret = secret_scan::long_secret();
    const std::string longer(4096, 'x');
    std::vector<Value> texts;
    std::vector<cbor::Entry> entries;
    for (std::uint64_t i = 0; i < 4; ++i) {
        texts.push_back(Value::text(secret));
        texts.push_back(Value::text(longer));
        entries.push_back(cbor::Entry{Value::uint(i), Value::text(secret)});
    }
    const Value values[] = {Value::array(std::move(texts)), Value::map(std::move(entries))};
    for (const Value& v : values) {
        std::vector<std::uint8_t> out;
        secret_scan::start();
        cbor::encode(v, out);
        const int left = secret_scan::stop();
        if (left != 0) std::printf("     %s: %d freed blocks held the text\n", v.is(Kind::Map) ? "map" : "array", left);
        CHECK_EQ(left, 0);
        CHECK(out.size() > 4 * secret.size());
        logos::sdk::wipe(out);
    }
}

#if LOGOS_SDK_EXCEPTIONS
// [SPEC INTERFACE §1.4.1, G276] Each `new` of an encode throws in turn: a map's entries, encoded apart, are wiped
// before they are freed, a nested map's too, and so is what the encode returning a vector had written. The form
// that appends to the caller's vector leaves what it wrote there, for the caller to wipe.
TEST(encode_without_memory_leaves_no_copy) {
    const std::string secret = secret_scan::long_secret();
    std::vector<cbor::Entry> inner, outer;
    for (std::uint64_t i = 0; i < 3; ++i) inner.push_back(cbor::Entry{Value::uint(i), Value::text(secret)});
    outer.push_back(cbor::Entry{Value::text("a"), Value::map(std::move(inner))});
    outer.push_back(cbor::Entry{Value::text(secret), Value::array({Value::text(secret)})});
    outer.push_back(cbor::Entry{Value::text("b"), Value::text(secret)});
    const Value v = Value::map(std::move(outer));
    for (const bool returned : {true, false}) {
        bool failed = true;
        int n = 1;
        for (; n < 200 && failed; ++n) {
            secret_scan::start();
            secret_scan::fail_new(n);
            std::vector<std::uint8_t> out;
            try {
                if (returned)
                    out = cbor::encode(v);
                else
                    cbor::encode(v, out);
                CHECK(out.size() > 6 * secret.size());
            } catch (const std::bad_alloc&) {
            }
            logos::sdk::wipe(out);
            failed = secret_scan::fail_new(0) == 0;
            const int left = secret_scan::stop();
            if (left != 0)
                std::printf("     new %d of %s: %d freed blocks held the text\n", n,
                            returned ? "encode(v)" : "encode(v, out)", left);
            CHECK_EQ(left, 0);
        }
        CHECK(!failed);
        CHECK(n > 10);
    }
}
#endif

TEST(writer_heads) {
    std::vector<std::uint8_t> out;
    cbor::Writer w(out);
    w.map(2);
    w.text("a");
    w.uint(500);
    w.text("b");
    w.array(1);
    w.nint(24);
    w.bytes(std::vector<std::uint8_t>{0xff});
    CHECK_EQ(test::hex(out), std::string("a261611901f4616281381841ff"));
}
