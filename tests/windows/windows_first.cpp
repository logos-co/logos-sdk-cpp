// tests/windows/windows_first.cpp: a module's file that includes <windows.h> before the SDK, and calls the two functions
// that the SDK declares under names of its own both ways.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <bcrypt.h>

#include <logos/sdk/sdk.hpp>

#include <cstdio>
#include <cstring>

namespace {
const int here = 0;
}

int main() {
    HMODULE by_windows = nullptr;
    const bool found = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                          reinterpret_cast<LPCWSTR>(&here), &by_windows) != 0;
    const bool pinned = logos::sdk::detail::win32::pin_library_of(&here);
    unsigned char a[32] = {}, b[32] = {}, none[32] = {};
    const bool drawn = BCryptGenRandom(nullptr, a, sizeof a, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 &&
                       logos::sdk::detail::win32::random_bytes(b, sizeof b);
    const bool differ = std::memcmp(a, b, sizeof a) != 0 && std::memcmp(b, none, sizeof b) != 0;
    const bool ok = found && by_windows == GetModuleHandleW(nullptr) && pinned && drawn && differ;
    std::printf("%s <windows.h> before the SDK: found %d, pinned %d, drawn %d, differ %d\n", ok ? "PASSED" : "FAILED", found, pinned,
                drawn, differ);
    return ok ? 0 : 1;
}
