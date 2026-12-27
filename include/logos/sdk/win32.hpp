// logos/sdk/win32.hpp: the calls of Windows that the SDK makes.
//
// [IMPL] Declared here, and not by <windows.h>: that header defines macros such as `min`, `near`, `small` and
// `ERROR`, and every module's author, and every name of a contract, would get them with the SDK. The declarations
// have names of the SDK's own, bound to the system's symbols, so a module may include <windows.h> as well: after the
// SDK, or before it with NOMINMAX defined.
#ifndef LOGOS_SDK_WIN32_HPP
#define LOGOS_SDK_WIN32_HPP

#if defined(_WIN32)

#if !defined(_WIN64)
#error "the Logos C++ SDK builds for 64-bit Windows only"
#endif
#if !defined(__GNUC__) && !defined(__clang__)
#error "the Logos C++ SDK for Windows needs GCC or Clang with the MinGW-w64 headers"
#endif

#include "config.hpp"

extern "C" {
// kernel32: BOOL GetModuleHandleExW(DWORD, LPCWSTR, HMODULE*)
int __stdcall logos_sdk_win32_get_module_handle_ex(unsigned long flags, const void* name_or_address,
                                                   void** module) __asm__("GetModuleHandleExW");
// bcrypt: NTSTATUS BCryptGenRandom(BCRYPT_ALG_HANDLE, PUCHAR, ULONG, ULONG)
long __stdcall logos_sdk_win32_gen_random(void* algorithm, unsigned char* out, unsigned long size,
                                          unsigned long flags) __asm__("BCryptGenRandom");
}

LOGOS_SDK_BEGIN
namespace detail::win32 {

// Keeps the library that holds `address` loaded for as long as the process lives.
inline bool pin_library_of(const void* address) noexcept {
    constexpr unsigned long kPin = 0x1;          // GET_MODULE_HANDLE_EX_FLAG_PIN
    constexpr unsigned long kFromAddress = 0x4;  // GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
    void* module = nullptr;
    return logos_sdk_win32_get_module_handle_ex(kPin | kFromAddress, address, &module) != 0;
}

// Fills `n` bytes from the system's random source; false when it refuses. Links `bcrypt`.
inline bool random_bytes(unsigned char* out, unsigned long n) noexcept {
    constexpr unsigned long kSystemPreferred = 0x2;  // BCRYPT_USE_SYSTEM_PREFERRED_RNG
    return logos_sdk_win32_gen_random(nullptr, out, n, kSystemPreferred) == 0;
}

}  // namespace detail::win32
LOGOS_SDK_END

#endif  // _WIN32

#endif  // LOGOS_SDK_WIN32_HPP
