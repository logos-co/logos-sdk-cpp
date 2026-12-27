// tests/check.hpp: the suites' own small harness (no test dependency; stepSDK-plan.md §3.1's rule).
//
//   TEST(name) { CHECK(cond); CHECK_EQ(a, b); }
//
// Each suite is one program; `main` runs every TEST in it, prints one line per failed check and a
// summary, and exits nonzero if anything failed. With CHECK_PROGRESS set, each test's name goes to
// stderr as it begins, so a run that does not end shows where it is. With CHECK_ONLY set, only the
// test of that name runs (for a planted control that would hang another test).
#ifndef LOGOS_SDK_TESTS_CHECK_HPP
#define LOGOS_SDK_TESTS_CHECK_HPP

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace check {

struct Case {
    const char* name;
    void (*fn)();
};

inline std::vector<Case>& cases() {
    static std::vector<Case> c;
    return c;
}

// Atomic: a callback on another thread checks too.
inline std::atomic<int>& failures() {
    static std::atomic<int> n{0};
    return n;
}

inline std::atomic<int>& checks() {
    static std::atomic<int> n{0};
    return n;
}

// The name of the test that runs.
inline const char*& running() {
    static const char* name = "";
    return name;
}

struct Register {
    Register(const char* name, void (*fn)()) { cases().push_back(Case{name, fn}); }
};

inline void fail(const char* file, int line, const std::string& what) {
    ++failures();
    std::printf("FAIL %s:%d: %s\n", file, line, what.c_str());
    std::fflush(stdout);
}

template <class T>
std::string show(const T& v) {
    if constexpr (requires { std::to_string(v); }) {
        return std::to_string(v);
    } else if constexpr (requires { std::string(v); }) {
        return "\"" + std::string(v) + "\"";
    } else {
        return "(value)";
    }
}

inline int run_all(const char* suite) {
    const bool progress = std::getenv("CHECK_PROGRESS") != nullptr;
    const char* only = std::getenv("CHECK_ONLY");
    std::size_t ran = 0;
    for (const Case& c : cases()) {
        if (only != nullptr && *only != '\0' && std::string(only) != c.name) continue;
        ++ran;
        if (progress) std::fprintf(stderr, "     test %s\n", c.name);
        const int before = failures();
        running() = c.name;
        c.fn();
        if (failures() != before) std::printf("     in %s\n", c.name);
    }
    const bool passed = ran != 0 && failures() == 0;
    std::printf("%s %s: %zu tests, %d checks, %d failed\n", passed ? "PASSED" : "FAILED", suite, ran,
                checks().load(), failures().load());
    return passed ? 0 : 1;
}

}  // namespace check

#define TEST(name)                                                  \
    static void name();                                             \
    static const ::check::Register name##_registered(#name, &name); \
    static void name()

#define CHECK(cond)                                                         \
    do {                                                                    \
        ++::check::checks();                                                \
        if (!(cond)) ::check::fail(__FILE__, __LINE__, "CHECK(" #cond ")"); \
    } while (0)

#define CHECK_EQ(a, b)                                                                                \
    do {                                                                                              \
        ++::check::checks();                                                                          \
        const auto& check_a_ = (a);                                                                   \
        const auto& check_b_ = (b);                                                                   \
        if (!(check_a_ == check_b_))                                                                  \
            ::check::fail(__FILE__, __LINE__,                                                         \
                          "CHECK_EQ(" #a ", " #b "): " + ::check::show(check_a_) + " vs " + ::check::show(check_b_)); \
    } while (0)

#define CHECK_MAIN(suite) \
    int main() { return ::check::run_all(suite); }

#endif  // LOGOS_SDK_TESTS_CHECK_HPP
