// logos/sdk/config.hpp: the language floor, the exception switch and the SDK's namespace.
//
// - C++20 is the floor [G616]. The generated C headers compile as C++17 to C++23 (INTERFACE l.579),
//   so only the SDK's own glue needs C++20.
// - The SDK builds and runs with exceptions off [G616]. `LOGOS_SDK_EXCEPTIONS` is 1 when the
//   translation unit has them; every catch in the SDK sits behind it.
// - Every SDK entity has hidden visibility, whatever flags the module passes [IMPL; G617]. Each module
//   carries its own copy of the SDK (two modules in one process never bind each other's symbols), and
//   an inline function's statics and an inline variable, which gcc would otherwise bind as
//   `STB_GNU_UNIQUE` for the whole process, stay local to the module. The export list stays required
//   (stepSDK-plan.md §4.4): it is what hides the `std::` instantiations a module makes itself.
#ifndef LOGOS_SDK_CONFIG_HPP
#define LOGOS_SDK_CONFIG_HPP

#if defined(_MSVC_LANG)
#define LOGOS_SDK_CPLUSPLUS _MSVC_LANG
#else
#define LOGOS_SDK_CPLUSPLUS __cplusplus
#endif

#if LOGOS_SDK_CPLUSPLUS < 202002L
#error "the Logos C++ SDK needs C++20 or later [G616]"
#endif

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
#define LOGOS_SDK_EXCEPTIONS 1
#else
#define LOGOS_SDK_EXCEPTIONS 0
#endif

#if defined(__GNUC__) || defined(__clang__)
#define LOGOS_SDK_HIDDEN __attribute__((visibility("hidden")))
#else
#define LOGOS_SDK_HIDDEN
#endif

// `namespace logos::sdk` with hidden visibility. Nested namespace definitions take no attributes, so
// the two levels are written out.
#define LOGOS_SDK_BEGIN \
    namespace logos {   \
    namespace sdk LOGOS_SDK_HIDDEN {
#define LOGOS_SDK_END \
    }                 \
    }

#include <cstdio>
#include <cstdlib>

LOGOS_SDK_BEGIN
namespace detail {

// [G613] A broken precondition: one line to standard error, then the process ends. It means the
// caller broke the ABI or the SDK's own contract, not that the module failed, so the exception policy
// (G611) does not apply.
[[noreturn]] inline void fatal(const char* what) noexcept {
    std::fputs("logos-sdk-cpp: fatal: ", stderr);
    std::fputs(what, stderr);
    std::fputc('\n', stderr);
    std::fflush(stderr);
    std::abort();
}

}  // namespace detail
LOGOS_SDK_END

#define LOGOS_SDK_REQUIRE(cond, what)                \
    do {                                             \
        if (!(cond)) ::logos::sdk::detail::fatal(what); \
    } while (0)

#endif  // LOGOS_SDK_CONFIG_HPP
