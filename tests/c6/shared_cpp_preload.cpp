// tests/c6/shared_cpp_preload.cpp: helper shared library linked dynamically against libstdc++.so.6
// for Fable P5 dual-compiler coload testing (stepSDK-plan §4.4, §6.6).
//
// Brings shared libstdc++.so.6 into a process before any static-runtime C++ module loads,
// exercising std::string, std::ostringstream, std::locale facets, and exception throw/catch.
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string>

extern "C" __attribute__((visibility("default"))) int logos_shared_preload_probe(int x) {
    try {
        std::ostringstream oss;
        oss.imbue(std::locale::classic());
        const auto& facet = std::use_facet<std::numpunct<char>>(oss.getloc());
        oss << "probe:" << x << ':' << facet.decimal_point();
        const std::string s = oss.str();
        if (s.empty()) return -1;
        throw std::runtime_error(s);
    } catch (const std::runtime_error& e) {
        if (e.what() == nullptr || e.what()[0] != 'p') return -2;
        return x + 1;
    } catch (...) {
        return -3;
    }
}
