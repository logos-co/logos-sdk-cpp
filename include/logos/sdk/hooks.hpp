// logos/sdk/hooks.hpp: what a generated `<stem>_module.cpp` forwards a module library's exported
// symbols to (stepSDK-plan.md §4.2; C2).
//
// `<stem>_module.cpp` defines every symbol the binding exports (INTERFACE §2.4, §2.6; G341), each as
// its C header declares it. `_MODULE_name` and `_MODULE_call_surface` are complete there, from the
// description; `_MODULE_init`, `_MODULE_apply_configuration`, `_MODULE_destroy`, `_MODULE_free` and
// `_MODULE_dispatch` forward to the hooks below with the same arguments, and each `_CALL_` function
// to its own hook, which `<stem>.hpp` declares in `logos::sdk::gen::desc_<stem>::calls` under the
// symbol's name.
//
// The hooks are the SDK's (C3 implements them); C2's tests link them to the stubs `logos-cpp-gen
// stubs` writes. Every hook is `noexcept`, so no exception leaves the library through an exported
// symbol (G611): [IMPL] the C header declares the symbols without an exception specification, which a
// C++ definition cannot add, so the guarantee is the hooks' rather than the symbols' own.
#ifndef LOGOS_SDK_HOOKS_HPP
#define LOGOS_SDK_HOOKS_HPP

#include "config.hpp"

#include <logos_types.h>

#include <cstddef>
#include <cstdint>

LOGOS_SDK_BEGIN
namespace hooks {

// [SPEC INTERFACE §2.4] One module instance from one initialization input.
logos_result_t init(const logos_module_init_input_t* input, logos_module_context_t** out_context) noexcept;

// [SPEC CONFIGURATION §6; INTERFACE §2.4] One complete configuration, applied to a live instance.
logos_result_t apply_configuration(logos_module_context_t* module, const std::uint8_t* configuration_cbor,
                                   std::size_t configuration_cbor_len) noexcept;

// [SPEC INTERFACE §2.4] Destroys one successfully initialized instance.
void destroy(logos_module_context_t* module) noexcept;

// [SPEC INTERFACE §2.6] Releases a response the instance allocated.
void free(logos_module_context_t* module, void* ptr) noexcept;

// [SPEC INTERFACE §2.6] The deterministic-CBOR dispatch entrypoint.
logos_result_t dispatch(logos_module_context_t* module, const char* method, const std::uint8_t* params_cbor,
                        std::size_t params_len, std::uint8_t** out_response_cbor,
                        std::size_t* out_response_len) noexcept;

}  // namespace hooks
LOGOS_SDK_END

#endif  // LOGOS_SDK_HOOKS_HPP
