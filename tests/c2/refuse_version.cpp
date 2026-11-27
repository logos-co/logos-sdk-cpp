// tests/c2/refuse_version.cpp: the renderer reads exactly format version 1 (G601).
//
//   refuse_version DESCRIPTION.lcnbd
//
// The description reads; the same description with `version` 0, 2 or 2^32 is refused before anything
// else in it is read, and the refusal names both versions.
#include "logos-cpp-gen/read_hand.hpp"

#include <logos/sdk/cbor.hpp>

#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace cbor = ::logos::sdk::cbor;

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: refuse_version DESCRIPTION.lcnbd\n";
        return 2;
    }
    std::ifstream f(argv[1], std::ios::binary);
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    try {
        (void)lcg::hand::read(bytes);
    } catch (const std::exception& e) {
        std::cerr << argv[1] << ": does not read: " << e.what() << "\n";
        return 1;
    }
    auto v = cbor::decode(bytes);
    if (!v || !v->is(cbor::Kind::Map)) {
        std::cerr << argv[1] << ": not a CBOR map\n";
        return 1;
    }
    int fail = 0;
    for (const std::uint64_t other : {std::uint64_t{0}, std::uint64_t{2}, std::uint64_t{1} << 32}) {
        cbor::Value w = *v;
        bool set = false;
        for (cbor::Entry& e : w.entries())
            if (e.key.is(cbor::Kind::Text) && e.key.text_view() == "version") {
                e.value = cbor::Value::uint(other);
                set = true;
            }
        if (!set) {
            std::cerr << argv[1] << ": no version entry\n";
            return 1;
        }
        const std::string want = "format version " + std::to_string(other) + ", and this renderer accepts version 1 only";
        try {
            (void)lcg::hand::read(cbor::encode(w));
            std::cerr << argv[1] << ": version " << other << " is read\n";
            fail = 1;
        } catch (const lcg::hand::ReadError& e) {
            if (std::string(e.what()).find(want) == std::string::npos) {
                std::cerr << argv[1] << ": version " << other << " refused as `" << e.what() << "`\n";
                fail = 1;
            }
        }
    }
    if (fail == 0) std::cout << argv[1] << ": versions 0, 2 and 2^32 refused\n";
    return fail;
}
