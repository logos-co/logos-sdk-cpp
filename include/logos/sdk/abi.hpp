// logos/sdk/abi.hpp: the fixed ABI types of `logos_types.h` (INTERFACE §5.2), for C++.
//
// The SDK includes the C header `lcn-gen` writes and never redeclares a C type
// (stepSDK-plan.md §4.1). What it adds:
// - `ErrorCode`, a scoped enumeration whose values are the header's enumerators;
// - the header's limits and ABI versions as typed constants;
// - views of the header's (pointer, length) pairs as `std::string_view` and `std::span`;
// - compile-time checks of the properties the SDK relies on when it passes these structs by value
//   or copies them (standard layout, trivially copyable).
// Layout itself is checked against the C compiler by `tests/layout` on every leg.
#ifndef LOGOS_SDK_ABI_HPP
#define LOGOS_SDK_ABI_HPP

#include "config.hpp"

#include <logos_types.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

LOGOS_SDK_BEGIN

// [SPEC INTERFACE §5.1, §5.2] The `logos.error_code` registry. The values are the C enumerators, so
// none is typed twice.
enum class ErrorCode : int {
    Ok = LOGOS_OK,
    MethodNotFound = LOGOS_ERR_METHOD_NOT_FOUND,
    InvalidParams = LOGOS_ERR_INVALID_PARAMS,
    Module = LOGOS_ERR_MODULE,
    NotAuthorised = LOGOS_ERR_NOT_AUTHORISED,
    Transport = LOGOS_ERR_TRANSPORT,
    Timeout = LOGOS_ERR_TIMEOUT,
    VersionMismatch = LOGOS_ERR_VERSION_MISMATCH,
    NotReady = LOGOS_ERR_NOT_READY,
    Cancelled = LOGOS_ERR_CANCELLED,
};

static_assert(sizeof(ErrorCode) == sizeof(logos_error_code_t));
static_assert(std::is_same_v<std::underlying_type_t<ErrorCode>, int>);

// [SPEC INTERFACE §5.1] This revision allocates 0 through 9 only.
inline constexpr int kLowestErrorCode = LOGOS_OK;
inline constexpr int kHighestErrorCode = LOGOS_ERR_CANCELLED;

constexpr bool is_allocated(int code) noexcept {
    return code >= kLowestErrorCode && code <= kHighestErrorCode;
}

constexpr logos_error_code_t to_c(ErrorCode c) noexcept {
    return static_cast<logos_error_code_t>(static_cast<int>(c));
}

constexpr ErrorCode from_c(logos_error_code_t c) noexcept {
    return static_cast<ErrorCode>(static_cast<int>(c));
}

// [SPEC INTERFACE §5.2] The bare names (`LOGOS_ERR_MODULE` is MODULE_ERROR, `LOGOS_ERR_TRANSPORT`
// is TRANSPORT_ERROR); an unallocated value has no name.
constexpr std::string_view name(ErrorCode c) noexcept {
    switch (c) {
        case ErrorCode::Ok: return "OK";
        case ErrorCode::MethodNotFound: return "METHOD_NOT_FOUND";
        case ErrorCode::InvalidParams: return "INVALID_PARAMS";
        case ErrorCode::Module: return "MODULE_ERROR";
        case ErrorCode::NotAuthorised: return "NOT_AUTHORISED";
        case ErrorCode::Transport: return "TRANSPORT_ERROR";
        case ErrorCode::Timeout: return "TIMEOUT";
        case ErrorCode::VersionMismatch: return "VERSION_MISMATCH";
        case ErrorCode::NotReady: return "NOT_READY";
        case ErrorCode::Cancelled: return "CANCELLED";
    }
    return {};
}

// [SPEC INTERFACE §5.1, §5.2] Limits.
inline constexpr std::size_t kMaxMessageBytes = LOGOS_ERROR_MESSAGE_MAX_LEN;
inline constexpr std::size_t kMaxDetailBytes = LOGOS_ERROR_DETAIL_MAX_LEN;

// [SPEC INTERFACE §2.6, §2.9, §5.2] ABI versions.
inline constexpr std::uint32_t kCMappingRevision = LOGOS_C_MAPPING_REVISION;
inline constexpr std::uint32_t kModuleInitAbiVersion = LOGOS_MODULE_INIT_ABI_VERSION;
inline constexpr std::uint32_t kRuntimeControlVtableAbiVersion = LOGOS_RUNTIME_CONTROL_VTABLE_ABI_VERSION;
inline constexpr std::uint32_t kRouteVtableAbiVersion = LOGOS_ROUTE_VTABLE_ABI_VERSION;
inline constexpr std::uint32_t kAsyncCallAbiVersion = LOGOS_ASYNC_CALL_ABI_VERSION;
inline constexpr std::uint32_t kAsyncProviderAbiVersion = LOGOS_ASYNC_PROVIDER_ABI_VERSION;
inline constexpr std::uint32_t kInvocationContextAbiVersion = LOGOS_INVOCATION_CONTEXT_ABI_VERSION;

// Views of the header's (pointer, length) pairs. A zero length may come with any pointer, null
// included (INTERFACE §2.3; the kit's `callrt` reads inputs the same way), so the view of one is
// empty without reading the pointer.
inline std::span<const std::uint8_t> bytes_view(const std::uint8_t* data, std::size_t len) noexcept {
    if (len == 0) return {};
    return {data, len};
}

inline std::string_view text_view(logos_utf8_view_t v) noexcept {
    if (v.len == 0) return {};
    return {reinterpret_cast<const char*>(v.data), v.len};
}

// What the SDK assumes of the fixed structs: it copies them, passes them by value and zeroes them.
template <class T>
inline constexpr bool kCStruct = std::is_standard_layout_v<T> && std::is_trivially_copyable_v<T> &&
                                 std::is_trivially_default_constructible_v<T>;

static_assert(kCStruct<logos_result_t>);
static_assert(kCStruct<logos_response_owner_t>);
static_assert(kCStruct<logos_module_init_input_t>);
static_assert(kCStruct<logos_runtime_control_binding_t>);
static_assert(kCStruct<logos_runtime_control_vtable_t>);
static_assert(kCStruct<logos_route_handle_t>);
static_assert(kCStruct<logos_route_vtable_t>);
static_assert(kCStruct<logos_async_call_t>);
static_assert(kCStruct<logos_async_call_vtable_t>);
static_assert(kCStruct<logos_async_options_t>);
static_assert(kCStruct<logos_async_callbacks_t>);
static_assert(kCStruct<logos_provider_invocation_t>);
static_assert(kCStruct<logos_async_provider_api_t>);
static_assert(kCStruct<logos_invocation_context_t>);
static_assert(kCStruct<logos_invocation_context_vtable_t>);
static_assert(kCStruct<logos_invocation_access_t>);
static_assert(kCStruct<logos_caller_view_t>);
static_assert(kCStruct<logos_utf8_view_t>);
static_assert(kCStruct<logos_schema_commitment_t>);
static_assert(kCStruct<logos_value_commitment_t>);
static_assert(kCStruct<logos_invalid_params_detail_t>);
static_assert(kCStruct<logos_invalid_params_path_segment_t>);
static_assert(kCStruct<logos_invalid_params_reason_t>);
static_assert(kCStruct<logos_error_detail_t>);

// The success status: code OK, no message, no detail.
constexpr logos_result_t ok_result() noexcept {
    return logos_result_t{LOGOS_OK, nullptr, nullptr, 0};
}

LOGOS_SDK_END

#endif  // LOGOS_SDK_ABI_HPP
