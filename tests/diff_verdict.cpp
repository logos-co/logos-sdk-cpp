// The SDK decoder's verdicts on the differential corpus, in the format of the Nim kit's
// (`tests/nim/c1_cbor_verdict.nim`): per input, `ok` or `<kind>@<offset>` under the strict defaults,
// with invalid UTF-8 kept, and at the depth floor of 128. The two files must be equal byte for byte
// (stepSDK-plan.md §3.6, Fable R9). On an `ok` it also checks that the input re-encodes byte for byte.
//
// Usage: diff_verdict CORPUS.hex OUT.txt
#include <logos/sdk/cbor.hpp>

#include "hex.hpp"

#include <cstdio>
#include <fstream>
#include <string>

namespace cbor = logos::sdk::cbor;

static std::string verdict(const std::vector<std::uint8_t>& d, const cbor::DecodeOptions& o, bool& reencoded) {
    auto r = cbor::decode(d, o);
    if (r) {
        if (cbor::encode(*r) != d) reencoded = false;
        return "ok";
    }
    const char* k = "?";
    switch (r.error().kind) {
        case cbor::ErrorKind::Malformed: k = "malformed"; break;
        case cbor::ErrorKind::NonDeterministic: k = "non-deterministic"; break;
        case cbor::ErrorKind::InvalidUtf8: k = "invalid-utf8"; break;
        case cbor::ErrorKind::TooDeep: k = "too-deep"; break;
    }
    return std::string(k) + "@" + std::to_string(r.error().offset);
}

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: diff_verdict CORPUS.hex OUT.txt\n");
        return 2;
    }
    std::ifstream in(argv[1]);
    std::FILE* out = std::fopen(argv[2], "w");
    if (!in || out == nullptr) return 2;
    cbor::DecodeOptions strict, keep, floor;
    keep.keep_invalid_utf8 = true;
    floor.max_depth = cbor::kMinMaxDepth;
    long n = 0, bad_reencode = 0;
    std::string line;
    while (std::getline(in, line)) {
        bool ok_hex = false;
        const auto d = test::unhex(line, &ok_hex);
        if (!ok_hex) {
            std::fprintf(stderr, "diff_verdict: line %ld is not hex\n", n + 1);
            return 2;
        }
        bool reencoded = true;
        const std::string v = verdict(d, strict, reencoded) + " " + verdict(d, keep, reencoded) + " " +
                              verdict(d, floor, reencoded);
        if (!reencoded) {
            ++bad_reencode;
            std::printf("FAIL re-encode differs: %s\n", line.c_str());
        }
        std::fprintf(out, "%s\n", v.c_str());
        ++n;
    }
    std::fclose(out);
    std::printf("diff_verdict: %ld inputs, %ld re-encode failures\n", n, bad_reencode);
    return bad_reencode == 0 ? 0 : 1;
}
