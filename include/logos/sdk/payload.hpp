// logos/sdk/payload.hpp: a payload's decode step and the failure a rejected payload answers
// (INTERFACE §4.4, §4.5, §4.5.1), as the kit's `iface/payload.nim` (`decodePayload`, `toFailure`).
//
// - `decode_payload`: one complete Logos deterministic-CBOR item. Text that is not UTF-8 decodes (its
//   flag says so), so the schema check can reject it as a schema mismatch at its path (§4.5). A float,
//   tag, null, undefined or other simple value except false and true, at any depth, is
//   non-deterministic CBOR and never reaches the schema check. Containers nest at most `max_depth`
//   levels (§4.5.1); [IMPL, as the kit] a limit below 128 is raised to 128.
// - `to_failure`: only INVALID_PARAMS carries detail, describing the caller's own input; a schema or
//   configuration-schema mismatch names the path to the offending item (empty: the value itself). A
//   payload past the depth limit is rejected without detail (§4.5.1). As the kit's, the failure
//   carries no message.
// The schema check between the two is the rendered code's (C2, C3).
#ifndef LOGOS_SDK_PAYLOAD_HPP
#define LOGOS_SDK_PAYLOAD_HPP

#include "abi.hpp"
#include "cbor.hpp"
#include "config.hpp"
#include "expected.hpp"
#include "failure.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

LOGOS_SDK_BEGIN

struct PayloadError {
    ErrorCode code = ErrorCode::InvalidParams;
    // None when no detail applies: nesting past the depth limit (§4.5.1), an unknown method.
    std::optional<InvalidParamsReason> reason;
    // From the rejected value's root to the offending item, for a schema or configuration-schema
    // mismatch.
    std::vector<PathSegment> path;
    std::string message;
};

// [SPEC INTERFACE §4.4, §4.5, §4.5.1] `code` is the code a rejection answers: INVALID_PARAMS for
// params and event data, MODULE_ERROR for a provider's result (the kit's `checkResult`).
inline Expected<cbor::Value, PayloadError> decode_payload(std::span<const std::uint8_t> data,
                                                          ErrorCode code = ErrorCode::InvalidParams,
                                                          std::size_t max_depth = cbor::kDefaultMaxDepth) {
    cbor::DecodeOptions o;
    o.keep_invalid_utf8 = true;
    o.max_depth = max_depth < cbor::kMinMaxDepth ? cbor::kMinMaxDepth : max_depth;
    auto v = cbor::decode(data, o);
    if (v) return std::move(*v);
    const cbor::DecodeError& e = v.error();
    PayloadError p;
    p.code = code;
    p.message = std::string(cbor::name(e.kind)) + " at offset " + std::to_string(e.offset) + ": " + e.what;
    switch (e.kind) {
        case cbor::ErrorKind::Malformed: p.reason = InvalidParamsReason::MalformedCbor; break;
        case cbor::ErrorKind::NonDeterministic: p.reason = InvalidParamsReason::NonDeterministicCbor; break;
        case cbor::ErrorKind::InvalidUtf8: p.reason = InvalidParamsReason::SchemaMismatch; break;  // kept, so not reached
        case cbor::ErrorKind::TooDeep: break;  // [SPEC INTERFACE §4.5.1] no detail
    }
    return unexpected(std::move(p));
}

// [SPEC INTERFACE §5.1] The invocation failure a dispatcher returns for a rejected payload.
inline Failure to_failure(const PayloadError& e) {
    Failure f(e.code);
    if (e.code == ErrorCode::InvalidParams && e.reason.has_value()) {
        const InvalidParamsReason r = *e.reason;
        if (r == InvalidParamsReason::SchemaMismatch || r == InvalidParamsReason::ConfigurationSchemaMismatch)
            f.detail = invalid_params_detail(r, e.path);
        else
            f.detail = invalid_params_detail(r);
    }
    return f;
}

LOGOS_SDK_END

#endif  // LOGOS_SDK_PAYLOAD_HPP
