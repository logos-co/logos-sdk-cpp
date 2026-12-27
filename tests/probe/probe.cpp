// C1's probe library: the SDK's building blocks behind exported C entries, each entry as C3 and C4
// will write them: clear this thread's diagnostics, run the body under the exception policy, answer
// with a status whose diagnostics live in this library's thread storage.
#include <logos/sdk/sdk.hpp>

#include "probe.h"

#include <chrono>
#include <cstring>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace sdk = logos::sdk;

struct c1probe {
    sdk::FailedState failed;
};

#define C1PROBE_EXPORT extern "C" __attribute__((visibility("default")))

C1PROBE_EXPORT c1probe_t* c1probe_create(void) noexcept {
    (void)sdk::install_terminate_handler();  // as `_MODULE_init` does
    return new (std::nothrow) c1probe;
}

#if LOGOS_SDK_EXCEPTIONS
// An exception with the host's text that no `catch` can have: `std::terminate`.
static void throw_text(const std::string& text) { throw std::runtime_error(text); }
static void throw_past_noexcept(const std::string& text) noexcept { throw_text(text); }
#endif

C1PROBE_EXPORT void c1probe_destroy(c1probe_t* p) noexcept { delete p; }

C1PROBE_EXPORT logos_result_t c1probe_call(c1probe_t* p, const char* op, const uint8_t* params, size_t params_len,
                                           uint8_t** out_response, size_t* out_response_len) noexcept {
    sdk::clear_last_failure();
    return sdk::guarded(p->failed, op, [&]() -> logos_result_t {
        const std::string_view o(op);
        if (o == "echo") {
            auto v = sdk::cbor::decode(sdk::bytes_view(params, params_len));
            if (!v) {
                const auto kind = v.error().kind;
                // [IMPL] probe only: C3's dispatcher maps decode verdicts to reasons.
                const auto reason = kind == sdk::cbor::ErrorKind::NonDeterministic
                                        ? sdk::InvalidParamsReason::NonDeterministicCbor
                                        : sdk::InvalidParamsReason::MalformedCbor;
                return sdk::failure_result(sdk::invalid_params(reason, "params: " + std::string(sdk::cbor::name(kind))));
            }
            std::vector<std::uint8_t> bytes = sdk::cbor::encode(*v);
            auto stored = sdk::store_response(bytes, out_response, out_response_len);
            sdk::wipe(bytes);
            v->wipe_tree();
            if (!stored) return sdk::failure_result(std::move(stored).error());
            return sdk::ok_result();
        }
        if (o == "long") return sdk::failure_result(sdk::module_error(std::string(600, 'L')));
        if (o == "nul") return sdk::failure_result(sdk::module_error(std::string("a\0b", 3)));
        if (o == "linger") {
            int* ended = nullptr;
            if (params_len != sizeof ended) return sdk::failure_result(sdk::module_error("not an address"));
            std::memcpy(&ended, params, sizeof ended);
            std::thread([ended] {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                thread_local std::string storage;  // a destructor of this library runs when the thread ends
                storage.assign(64, 'x');
                __atomic_store_n(ended, 1, __ATOMIC_RELEASE);
            }).detach();
            return sdk::ok_result();
        }
#if LOGOS_SDK_EXCEPTIONS
        if (o == "throw") throw std::runtime_error("what() text that must not leave the library");
        const std::string text(reinterpret_cast<const char*>(params), params_len);
        if (o == "terminate") throw_past_noexcept(text);
        if (o == "terminate_own_thread") std::thread([text] { throw_past_noexcept(text); }).join();
#endif
        return sdk::failure_result(sdk::Failure(sdk::ErrorCode::MethodNotFound, "no such op"));
    });
}

C1PROBE_EXPORT void c1probe_free(c1probe_t*, void* response) noexcept { sdk::free_response(response); }

C1PROBE_EXPORT logos_result_t c1probe_typed(c1probe_t* p, const char* text, size_t list_count,
                                            c1probe_outputs_t* out, logos_response_owner_t* owner) noexcept {
    sdk::clear_last_failure();
    return sdk::guarded(p->failed, "typed", [&]() -> logos_result_t {
        const std::string_view t(text);
        if (t == "fail") sdk::testing::fail_arena_allocation(2);
        sdk::CallArena arena;
        auto copy = arena.text(t);
        if (!copy) return sdk::failure_result(std::move(copy).error());
        const uint8_t* blob = nullptr;
        size_t blob_len = 0;
        auto b = arena.bytes(std::span(reinterpret_cast<const std::uint8_t*>(t.data()), t.size()), blob, blob_len);
        if (!b) return sdk::failure_result(std::move(b).error());
        auto list = arena.list<std::uint64_t>(list_count);
        if (!list) return sdk::failure_result(std::move(list).error());
        for (size_t i = 0; i < list_count; ++i) (*list)[i] = list_count + i;
        *out = c1probe_outputs_t{*copy, blob, blob_len, *list, list_count};
        *owner = arena.owner();
        return sdk::ok_result();
    });
}

C1PROBE_EXPORT long c1probe_live_blocks(void) noexcept { return sdk::testing::arena_blocks(); }

C1PROBE_EXPORT int c1probe_report_due(c1probe_t* p) noexcept { return p->failed.take_report() ? 1 : 0; }

C1PROBE_EXPORT int c1probe_exceptions(void) noexcept { return LOGOS_SDK_EXCEPTIONS; }
