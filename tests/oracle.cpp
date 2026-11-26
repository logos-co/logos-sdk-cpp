// The codec on core's oracle vectors (stepSDK-plan.md §3.6; G619): `sdk/tests/vectors/cbor/decode.json`
// at ce16e2e, written by core's independent `oracle/dcbor.py`, as core's `test_cbor.nim` runs them for
// the Nim kit and SDK-0's spike 3 ran them for Rust.
//
// Input: one `expect<TAB>hex<TAB>note` line per vector (`flake.nix` extracts them from the JSON), and
// the number of vectors the JSON holds, so a vector the extraction missed fails the run.
// - Each vector's verdict must be the oracle's: ok, malformed, non-deterministic, invalid-utf8 or
//   too-deep.
// - Every ok vector re-encodes byte for byte.
// - Every invalid-utf8 vector decodes on the payload path (invalid text kept for the validator) and
//   re-encodes byte for byte.
//
// Usage: oracle VECTORS.tsv COUNT
#include <logos/sdk/cbor.hpp>

#include "hex.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>

namespace cbor = logos::sdk::cbor;

static std::string klass(const logos::sdk::Expected<cbor::Value, cbor::DecodeError>& r) {
    if (r) return "ok";
    switch (r.error().kind) {
        case cbor::ErrorKind::Malformed: return "malformed";
        case cbor::ErrorKind::NonDeterministic: return "non-deterministic";
        case cbor::ErrorKind::InvalidUtf8: return "invalid-utf8";
        case cbor::ErrorKind::TooDeep: return "too-deep";
    }
    return "?";
}

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: oracle VECTORS.tsv COUNT\n");
        return 2;
    }
    std::ifstream in(argv[1]);
    const long want = std::strtol(argv[2], nullptr, 10);
    cbor::DecodeOptions keep;
    keep.keep_invalid_utf8 = true;
    std::map<std::string, std::pair<int, int>> by;
    int pass = 0, fail = 0;
    long seen = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        ++seen;
        const auto t1 = line.find('\t');
        const auto t2 = line.find('\t', t1 + 1);
        const std::string expect = line.substr(0, t1);
        const std::string h = line.substr(t1 + 1, t2 == std::string::npos ? std::string::npos : t2 - t1 - 1);
        const std::string note = t2 == std::string::npos ? "" : line.substr(t2 + 1);
        bool ok_hex = false;
        const auto data = test::unhex(h, &ok_hex);
        auto r = cbor::decode(data);
        bool good = ok_hex && klass(r) == expect;
        if (good && expect == "ok") good = cbor::encode(*r) == data;
        if (good && expect == "invalid-utf8") {
            auto k = cbor::decode(data, keep);
            good = k.has_value() && cbor::encode(*k) == data;
        }
        auto& e = by[expect];
        if (good) {
            ++pass;
            ++e.first;
        } else {
            ++fail;
            ++e.second;
            std::printf("FAIL %s %s (%s): got %s\n", expect.c_str(), h.c_str(), note.c_str(), klass(r).c_str());
        }
    }
    if (seen != want) {
        ++fail;
        std::printf("FAIL read %ld vectors, the oracle file holds %ld\n", seen, want);
    }
    for (const auto& [k, v] : by) std::printf("%s: %d pass, %d fail\n", k.c_str(), v.first, v.second);
    std::printf("%s oracle: %ld vectors, %d pass, %d fail\n", fail == 0 ? "PASSED" : "FAILED", seen, pass, fail);
    return fail == 0 ? 0 : 1;
}
