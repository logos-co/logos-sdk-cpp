// logos/sdk/provider.hpp: shared-mode provider runtime (stepSDK-plan.md §4.1-§4.3; C3).
//
// Implements the shared-mode native module provider boundary (INTERFACE §2.4, §2.6, §2.7, §2.8,
// §2.9.3; CONFIGURATION §6, §8):
// - ABI input validation (`check_init_input`, `check_runtime_control`, `check_invocation_context`,
//   `check_configuration_bytes`, `check_caller_view`, `read_status`), matching `logos_sdk_common/abi/checks`.
// - `Services`, `Invocation`, `ModuleInit`, `Caller`, `ConfigurationRoots`.
// - Shared-mode lifecycle and dispatch helpers (`shared_init_unconfigured`, `shared_init_configured`,
//   `shared_apply_configuration`, `shared_destroy`, `shared_free`, `shared_dispatch`, `dispatch_method`),
//   all guarded by the exception policy (G611, G612) with `report_failure` on first panic.
// - Iterative heap-stack C <-> CBOR conversion drivers (`run_c_in`, `run_c_out`) and common-schema C
//   converters for the generated `_CALL_*` typed provider functions (INTERFACE §2.4, §4.5.1; I72).
#ifndef LOGOS_SDK_PROVIDER_HPP
#define LOGOS_SDK_PROVIDER_HPP

#include "abi.hpp"
#include "arena.hpp"
#include "cbor.hpp"
#include "codec.hpp"
#include "config.hpp"
#include "expected.hpp"
#include "failure.hpp"
#include "guard.hpp"
#include "owner.hpp"
#include "payload.hpp"
#include "schema.hpp"
#include "utf8.hpp"
#include "wipe.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

LOGOS_SDK_BEGIN

// --- ABI checks (INTERFACE §2.6, §2.9.3, §5.2; I66) ----------------------------------------------

namespace abi_check {

inline Result<void> versioned(std::string_view what, std::uint32_t version, std::size_t size,
                              std::uint32_t supported, std::size_t extent) {
    if (version != supported) {
        return unexpected(Failure(ErrorCode::VersionMismatch,
                                  std::string(what) + ": unsupported version " + std::to_string(version)));
    }
    if (size < extent) {
        return unexpected(Failure(ErrorCode::VersionMismatch,
                                  std::string(what) + ": struct_size " + std::to_string(size) + " is too small"));
    }
    return {};
}

inline Result<void> check_runtime_control(const logos_runtime_control_binding_t* b) {
    constexpr std::string_view what = "Runtime Control binding";
    if (b == nullptr || b->vtable == nullptr) return unexpected(module_error("Runtime Control binding: null vtable"));
    if (b->state == nullptr) return unexpected(module_error("Runtime Control binding: null state"));
    const logos_runtime_control_vtable_t* v = b->vtable;
    constexpr std::size_t kExtent =
        offsetof(logos_runtime_control_vtable_t, observe_subscription_end) + sizeof(v->observe_subscription_end);
    if (auto r = versioned(what, v->abi_version, v->struct_size, kRuntimeControlVtableAbiVersion, kExtent); !r)
        return r;
    if (v->call == nullptr || v->release_response == nullptr || v->subscribe == nullptr ||
        v->unsubscribe == nullptr || v->materialize_route == nullptr || v->connect_remote == nullptr ||
        v->release == nullptr || v->prepare_call == nullptr || v->observe_subscription_end == nullptr) {
        return unexpected(module_error("Runtime Control binding: null required operation"));
    }
    return {};
}

inline Result<void> check_invocation_context(const logos_invocation_context_t* c) {
    constexpr std::string_view what = "invocation context";
    if (c == nullptr || c->vtable == nullptr) return unexpected(module_error("invocation context: null vtable"));
    if (c->state == nullptr) return unexpected(module_error("invocation context: null state"));
    const logos_invocation_context_vtable_t* v = c->vtable;
    constexpr std::size_t kExtent = offsetof(logos_invocation_context_vtable_t, publish) + sizeof(v->publish);
    if (auto r = versioned(what, v->abi_version, v->struct_size, kInvocationContextAbiVersion, kExtent); !r) return r;
    if (v->caller == nullptr || v->is_cancelled == nullptr || v->publish == nullptr) {
        return unexpected(module_error("invocation context: null required operation"));
    }
    return {};
}

inline Result<void> check_configuration_bytes(const std::uint8_t* p, std::size_t len, bool required) {
    if (p == nullptr && len == 0) {
        if (required) return unexpected(Failure(ErrorCode::InvalidParams, "configuration: absent"));
        return {};
    }
    if (p == nullptr || len == 0) {
        return unexpected(Failure(ErrorCode::InvalidParams, "configuration: pointer and length disagree"));
    }
    auto decoded = cbor::decode(std::span<const std::uint8_t>(p, len));
    if (!decoded) {
        return unexpected(Failure(ErrorCode::InvalidParams, "configuration: not one deterministic-CBOR value"));
    }
    decoded->wipe_tree();
    return {};
}

inline Result<void> check_init_input(const logos_module_init_input_t* input, bool declares_events) {
    constexpr std::string_view what = "initialization input";
    if (input == nullptr) return unexpected(module_error("initialization input: null"));
    constexpr std::size_t kExtent =
        offsetof(logos_module_init_input_t, invocation_access) + sizeof(input->invocation_access);
    if (auto r = versioned(what, input->abi_version, input->struct_size, kModuleInitAbiVersion, kExtent); !r)
        return r;
    if (input->runtime_control == nullptr) return unexpected(module_error("initialization input: null runtime_control"));
    if (auto r = check_runtime_control(input->runtime_control); !r) return r;
    if (input->invocation_access.state == nullptr)
        return unexpected(module_error("initialization input: null invocation_access.state"));
    if (input->invocation_access.current == nullptr)
        return unexpected(module_error("initialization input: null invocation_access.current"));
    if (declares_events && input->publish == nullptr)
        return unexpected(module_error("initialization input: the call surface declares events but publish is null"));
    if (auto r = check_configuration_bytes(input->configuration_cbor, input->configuration_cbor_len, false); !r)
        return r;
    if (input->state_dir != nullptr) {
        const std::string_view dir(input->state_dir);
        if (!is_valid_utf8(dir)) return unexpected(Failure(ErrorCode::InvalidParams, "state_dir is not UTF-8"));
    }
    return {};
}

inline bool check_utf8_view(logos_utf8_view_t v, bool present) noexcept {
    if (!present) return v.data == nullptr && v.len == 0;
    return v.data != nullptr && v.len > 0 && is_valid_utf8(std::span<const std::uint8_t>(v.data, v.len));
}

inline Result<void> check_caller_view(const logos_caller_view_t& v) {
    if (v.kind == LOGOS_CALLER_MODULE) {
        if (!check_utf8_view(v.runtime_instance_id, true) || !check_utf8_view(v.module_instance_id, true))
            return unexpected(module_error("caller view: a module caller needs both identifiers"));
        return {};
    }
    if (v.kind == LOGOS_CALLER_SYSTEM_SERVICE) {
        if (!check_utf8_view(v.runtime_instance_id, true) || !check_utf8_view(v.module_instance_id, false))
            return unexpected(module_error("caller view: invalid system-service caller view"));
        return {};
    }
    return unexpected(module_error("caller view: unknown kind"));
}

// [SPEC INTERFACE §5.1, §5.2] Checks a returned `logos_result_t`, copying valid diagnostics.
inline Result<void> read_status(const logos_result_t& r) {
    const int code = static_cast<int>(r.code);
    if (!is_allocated(code)) return unexpected(Failure(ErrorCode::Module));
    std::optional<std::string> msg;
    if (r.message != nullptr) {
        std::size_t n = 0;
        while (n <= kMaxMessageBytes && r.message[n] != '\0') ++n;
        if (n > kMaxMessageBytes) return unexpected(Failure(ErrorCode::Module));
        const std::string_view sv(r.message, n);
        if (!is_valid_utf8(sv)) return unexpected(Failure(ErrorCode::Module));
        msg.emplace(sv);
    }
    std::vector<std::uint8_t> det;
    if (r.detail != nullptr || r.detail_len != 0) {
        if (r.detail == nullptr || r.detail_len == 0 || r.detail_len > kMaxDetailBytes) {
            wipe(msg);
            return unexpected(Failure(ErrorCode::Module));
        }
        det.assign(r.detail, r.detail + r.detail_len);
    }
    if (code == LOGOS_OK) {
        if (msg.has_value() || !det.empty()) {
            wipe(msg);
            wipe(det);
            return unexpected(Failure(ErrorCode::Module));
        }
        return {};
    }
    Failure f(from_c(r.code));
    f.message = std::move(msg);
    f.detail = std::move(det);
    if (failure_problem(f) != nullptr) {
        f.wipe_all();
        return unexpected(Failure(ErrorCode::Module));
    }
    return unexpected(std::move(f));
}

}  // namespace abi_check

// --- Public shared-mode provider types -----------------------------------------------------------

enum class CallerKind : std::uint8_t {
    Module,
    SystemService,
};

struct Caller {
    CallerKind kind = CallerKind::Module;
    std::string runtime_instance;
    std::optional<std::string> module_instance;
};

struct ConfigurationRoots {
    std::array<std::uint8_t, 32> schema_root{};
    std::array<std::uint8_t, 32> subtree_root{};
};

// Runtime bindings received at `_MODULE_init` (INTERFACE §2.6, §2.9.3, §5.2).
// Plain value copy of pointers that remain valid until `_MODULE_destroy` returns.
class Services {
public:
    Services() noexcept = default;
    explicit Services(const logos_module_init_input_t& input) noexcept
        : runtime_control_(input.runtime_control),
          publish_fn_(input.publish),
          publish_user_data_(input.publish_user_data),
          invocation_access_(input.invocation_access) {}

    const logos_runtime_control_binding_t* runtime_control() const noexcept { return runtime_control_; }
    bool has_publish() const noexcept { return publish_fn_ != nullptr; }

    Result<void> publish_encoded(std::string_view event_id, std::span<const std::uint8_t> data) const {
        if (publish_fn_ == nullptr) return unexpected(Failure(ErrorCode::NotReady, "this instance has no publish callback"));
        if (data.empty()) return unexpected(module_error("an event payload is one CBOR map"));
        std::string id(event_id);
        const logos_error_code_t rc = publish_fn_(publish_user_data_, id.c_str(), data.data(), data.size());
        const int code = static_cast<int>(rc);
        if (!is_allocated(code)) return unexpected(module_error("the publish callback returned an unallocated code"));
        if (code == LOGOS_OK) return {};
        return unexpected(Failure(from_c(rc), "the publish callback refused " + id));
    }

    template <class Event>
    Result<void> publish(std::string_view event_id, const Event& ev) const {
        auto enc = encode(ev);
        if (!enc) return unexpected(module_error("the event payload does not match its schema"));
        auto r = publish_encoded(event_id, *enc);
        wipe(*enc);
        return r;
    }

    Result<void> publish_scoped_encoded(std::string_view event_id, std::span<const std::uint8_t> data) const {
        auto c = active_invocation();
        if (!c) return unexpected(std::move(c).error());
        if (data.empty()) return unexpected(module_error("an event payload is one CBOR map"));
        std::string id(event_id);
        const logos_result_t r = (*c)->vtable->publish(*c, id.c_str(), data.data(), data.size());
        return abi_check::read_status(r);
    }

    template <class Event>
    Result<void> publish_scoped(std::string_view event_id, const Event& ev) const {
        auto enc = encode(ev);
        if (!enc) return unexpected(module_error("the event payload does not match its schema"));
        auto r = publish_scoped_encoded(event_id, *enc);
        wipe(*enc);
        return r;
    }

    Result<Caller> caller() const {
        auto c = active_invocation();
        if (!c) return unexpected(std::move(c).error());
        logos_caller_view_t view{};
        const logos_result_t r = (*c)->vtable->caller(*c, &view);
        if (auto st = abi_check::read_status(r); !st) return unexpected(std::move(st).error());
        if (auto chk = abi_check::check_caller_view(view); !chk) return unexpected(std::move(chk).error());
        Caller out;
        out.kind = view.kind == LOGOS_CALLER_MODULE ? CallerKind::Module : CallerKind::SystemService;
        out.runtime_instance.assign(text_view(view.runtime_instance_id));
        if (view.kind == LOGOS_CALLER_MODULE) out.module_instance.emplace(text_view(view.module_instance_id));
        return out;
    }

    bool is_cancelled() const noexcept {
        const logos_invocation_context_t* c = current_invocation();
        if (c == nullptr) return false;
        if (!abi_check::check_invocation_context(c)) return false;
        return c->vtable->is_cancelled(c);
    }

    // [G611, G612] Reports an unrecoverable module failure once through Runtime Control.
    void report_failure(std::string_view reason) const noexcept {
        if (runtime_control_ == nullptr || runtime_control_->vtable == nullptr ||
            runtime_control_->vtable->call == nullptr)
            return;
        catch_all([&] {
            std::vector<std::uint8_t> req;
            cbor::Writer w(req);
            if (!reason.empty()) {
                w.map(1);
                w.text("reason");
                w.text(reason);
            } else {
                w.map(0);
            }
            std::uint8_t* out_buf = nullptr;
            std::size_t out_len = 0;
            const logos_result_t r = runtime_control_->vtable->call(runtime_control_, "report_failure", req.data(),
                                                                    req.size(), &out_buf, &out_len);
            if (r.code == LOGOS_OK && out_buf != nullptr && runtime_control_->vtable->release_response != nullptr) {
                runtime_control_->vtable->release_response(runtime_control_, out_buf, out_len);
            }
        });
    }

private:
    const logos_invocation_context_t* current_invocation() const noexcept {
        if (invocation_access_.current == nullptr) return nullptr;
        return invocation_access_.current(invocation_access_.state);
    }

    Result<const logos_invocation_context_t*> active_invocation() const {
        const logos_invocation_context_t* c = current_invocation();
        if (c == nullptr) return unexpected(Failure(ErrorCode::NotReady, "no active provider entry on this thread"));
        if (auto chk = abi_check::check_invocation_context(c); !chk) return unexpected(std::move(chk).error());
        return c;
    }

    const logos_runtime_control_binding_t* runtime_control_ = nullptr;
    logos_publish_fn publish_fn_ = nullptr;
    void* publish_user_data_ = nullptr;
    logos_invocation_access_t invocation_access_{};
};

// Shared-mode provider invocation context passed to every generated handler.
class Invocation {
public:
    explicit Invocation(const Services& services) noexcept : services_(&services) {}
    Invocation(const Invocation&) = delete;
    Invocation& operator=(const Invocation&) = delete;

    const Services& services() const noexcept { return *services_; }
    Result<Caller> caller() const { return services_->caller(); }
    bool is_cancelled() const noexcept { return services_->is_cancelled(); }

    Result<void> publish_scoped_encoded(std::string_view event_id, std::span<const std::uint8_t> data) const {
        return services_->publish_scoped_encoded(event_id, data);
    }

    template <class Event>
    Result<void> publish_scoped(std::string_view event_id, const Event& ev) const {
        return services_->publish_scoped(event_id, ev);
    }

private:
    const Services* services_;
};

// Copied initialization data handed to the module author's factory (INTERFACE §2.6).
struct ModuleInit {
    Services services;
    std::optional<std::string> state_dir;
    std::optional<std::vector<std::uint8_t>> configuration;
    std::optional<std::uint64_t> configuration_revision;
};

// --- Shared-mode provider runtime internals ------------------------------------------------------

namespace provider {

inline constexpr std::size_t kMaxConfigValueBytes = 8u * 1024u * 1024u;
inline constexpr std::size_t kMaxTypedCount = static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());

template <class Base>
struct SharedContext {
    Services services;
    FailedState failed;
    std::unique_ptr<Base> instance;

    SharedContext(Services s, std::unique_ptr<Base> inst) noexcept : services(s), instance(std::move(inst)) {}
};

// [G611, G612] Guarded entry execution that reports the first caught exception to Runtime Control.
template <class Base, class F>
    requires std::is_invocable_r_v<logos_result_t, F&>
inline logos_result_t guarded_report(SharedContext<Base>& ctx, std::string_view method, F&& body) noexcept {
    if (ctx.failed.failed()) return text_result(ErrorCode::Module, {kFailedInstanceText});
#if LOGOS_SDK_EXCEPTIONS
    try {
        return body();
    } catch (...) {
    }
    const ::logos::sdk::detail::PanicText reason(method);
    ctx.failed.mark_failed(reason.view());
    ::logos::sdk::detail::note_caught(method);
    if (ctx.failed.take_report()) ctx.services.report_failure(ctx.failed.reason());
    return text_result(ErrorCode::Module, {reason.view()});
#else
    (void)method;
    return body();
#endif
}

// [SPEC CONFIG §6 l.229-234] Validates one `logos.module_configuration.configuration_input`.
inline Result<std::pair<cbor::Value, std::uint64_t>> check_configuration_input(
    std::span<const std::uint8_t> bytes, const ConfigurationRoots& expected, schema::At root_at) {
    auto env = decode_payload(bytes);
    if (!env) return unexpected(to_failure(env.error()));
    if (!env->is(cbor::Kind::Map) || env->entries().size() != 3) {
        env->wipe_tree();
        return unexpected(Failure(ErrorCode::InvalidParams, "the configuration input is not one"));
    }
    const cbor::Value* commitment = env->find("schema_commitment");
    const cbor::Value* value = env->find("value");
    const cbor::Value* revision = env->find("value_revision");
    if (commitment == nullptr || value == nullptr || revision == nullptr || !commitment->is(cbor::Kind::Map) ||
        !value->is(cbor::Kind::Bytes) || !revision->is(cbor::Kind::Uint)) {
        env->wipe_tree();
        return unexpected(Failure(ErrorCode::InvalidParams, "the configuration input is not one"));
    }
    auto field_text_eq = [&](const cbor::Value& m, std::string_view k, std::string_view want) {
        const cbor::Value* f = m.find(k);
        return f != nullptr && f->is(cbor::Kind::Text) && f->valid_utf8() && f->text_view() == want;
    };
    auto field_bstr32 = [&](const cbor::Value& m, std::string_view k) -> const std::uint8_t* {
        const cbor::Value* f = m.find(k);
        if (f == nullptr || !f->is(cbor::Kind::Bytes) || f->data().size() != 32) return nullptr;
        return f->data().data();
    };
    const std::uint8_t* got_root = field_bstr32(*commitment, "schema_root");
    const std::uint8_t* got_sub = field_bstr32(*commitment, "schema_subtree_root");
    const bool valid_commitment =
        commitment->entries().size() == 5 &&
        field_text_eq(*commitment, "commitment_model", LOGOS_SCHEMA_COMMITMENT_COMMITMENT_MODEL_LITERAL) &&
        field_text_eq(*commitment, "hash_profile", LOGOS_SCHEMA_COMMITMENT_HASH_PROFILE_LITERAL) &&
        field_text_eq(*commitment, "hash_suite", LOGOS_SCHEMA_COMMITMENT_HASH_SUITE_LITERAL) &&
        got_root != nullptr && got_sub != nullptr;
    const auto data = value->data();
    const std::uint64_t rev = revision->arg();
    if (!valid_commitment || data.empty() || data.size() > kMaxConfigValueBytes) {
        env->wipe_tree();
        return unexpected(Failure(ErrorCode::InvalidParams, "the configuration input is not one"));
    }
    if (std::memcmp(got_root, expected.schema_root.data(), 32) != 0 ||
        std::memcmp(got_sub, expected.subtree_root.data(), 32) != 0) {
        env->wipe_tree();
        return unexpected(Failure(ErrorCode::VersionMismatch, "the configuration is for another configuration schema"));
    }
    auto v = decode_payload(data);
    env->wipe_tree();
    if (!v) return unexpected(to_failure(v.error()));
    std::vector<cbor::Value> path;
    if (!schema::validate(root_at, *v, path, false)) {
        v->wipe_tree();
        Failure f(ErrorCode::InvalidParams);
        f.detail = invalid_params_detail(InvalidParamsReason::ConfigurationSchemaMismatch, path);
        return unexpected(std::move(f));
    }
    return std::pair<cbor::Value, std::uint64_t>{std::move(*v), rev};
}

inline ModuleInit copy_init_input(const logos_module_init_input_t& input) {
    ModuleInit init;
    init.services = Services(input);
    if (input.state_dir != nullptr) init.state_dir.emplace(input.state_dir);
    if (input.configuration_cbor != nullptr && input.configuration_cbor_len > 0) {
        init.configuration.emplace(input.configuration_cbor, input.configuration_cbor + input.configuration_cbor_len);
    }
    return init;
}

template <class Base, class CreateFn>
inline logos_result_t shared_init_unconfigured(const logos_module_init_input_t* input,
                                               logos_module_context_t** out_context, bool declares_events,
                                               CreateFn&& create_fn) noexcept {
    clear_last_failure();
    if (out_context == nullptr) return failure_result(module_error("null out_context"));
    *out_context = nullptr;
    return guarded_init([&]() -> logos_result_t {
        if (auto chk = abi_check::check_init_input(input, declares_events); !chk)
            return failure_result(std::move(chk).error());
        if (input->configuration_cbor != nullptr)
            return failure_result(Failure(ErrorCode::InvalidParams, "the module declares no configuration"));
        const ModuleInit init = copy_init_input(*input);
        auto inst = create_fn(init);
        if (!inst) return failure_result(std::move(inst).error());
        if (!*inst) return failure_result(module_error("create returned null instance"));
        auto* ctx = new (std::nothrow) SharedContext<Base>(init.services, std::move(*inst));
        if (ctx == nullptr) return failure_result(module_error("out of memory for the module context"));
        *out_context = reinterpret_cast<logos_module_context_t*>(ctx);
        return ok_result();
    });
}

template <class Base, class ConfigT, class CreateFn>
inline logos_result_t shared_init_configured(const logos_module_init_input_t* input,
                                             logos_module_context_t** out_context, bool declares_events,
                                             const ConfigurationRoots& roots, schema::At root_at,
                                             CreateFn&& create_fn) noexcept {
    clear_last_failure();
    if (out_context == nullptr) return failure_result(module_error("null out_context"));
    *out_context = nullptr;
    return guarded_init([&]() -> logos_result_t {
        if (auto chk = abi_check::check_init_input(input, declares_events); !chk)
            return failure_result(std::move(chk).error());
        ModuleInit init = copy_init_input(*input);
        if (!init.configuration.has_value())
            return failure_result(Failure(ErrorCode::InvalidParams, "the module declares a configuration"));
        auto checked = check_configuration_input(*init.configuration, roots, root_at);
        if (!checked) return failure_result(std::move(checked).error());
        init.configuration_revision = checked->second;
        ConfigT cfg = from_checked<ConfigT>(checked->first);
        checked->first.wipe_tree();
        auto inst = create_fn(init, cfg);
        if (!inst) return failure_result(std::move(inst).error());
        if (!*inst) return failure_result(module_error("create returned null instance"));
        auto* ctx = new (std::nothrow) SharedContext<Base>(init.services, std::move(*inst));
        if (ctx == nullptr) return failure_result(module_error("out of memory for the module context"));
        *out_context = reinterpret_cast<logos_module_context_t*>(ctx);
        return ok_result();
    });
}

template <class Base, class ConfigT>
inline logos_result_t shared_apply_configuration(logos_module_context_t* module, const std::uint8_t* cfg_cbor,
                                                 std::size_t cfg_len, const ConfigurationRoots& roots,
                                                 schema::At root_at) noexcept {
    clear_last_failure();
    if (module == nullptr) return failure_result(module_error("null module context"));
    auto* ctx = reinterpret_cast<SharedContext<Base>*>(module);
    return guarded_report(*ctx, "apply_configuration", [&]() -> logos_result_t {
        if (auto chk = abi_check::check_configuration_bytes(cfg_cbor, cfg_len, true); !chk)
            return failure_result(std::move(chk).error());
        auto checked = check_configuration_input(bytes_view(cfg_cbor, cfg_len), roots, root_at);
        if (!checked) return failure_result(std::move(checked).error());
        ConfigT cfg = from_checked<ConfigT>(checked->first);
        checked->first.wipe_tree();
        auto r = ctx->instance->apply_configuration(cfg);
        if (!r) return failure_result(std::move(r).error());
        return ok_result();
    });
}

template <class Base>
inline void shared_destroy(logos_module_context_t* module) noexcept {
    clear_last_failure();
    if (module == nullptr) return;
    auto* ctx = reinterpret_cast<SharedContext<Base>*>(module);
    guarded_destroy([&] {
        if (ctx->instance) ctx->instance->destroy();
    });
    guarded_destroy([&] { delete ctx; });
}

inline void shared_free(logos_module_context_t* module, void* ptr) noexcept {
    clear_last_failure();
    (void)module;
    free_response(ptr);
}

template <class Base, class RouteFn>
inline logos_result_t shared_dispatch(logos_module_context_t* module, const char* method,
                                      const std::uint8_t* params_cbor, std::size_t params_len,
                                      std::uint8_t** out_response_cbor, std::size_t* out_response_len,
                                      RouteFn&& route_fn) noexcept {
    clear_last_failure();
    if (out_response_cbor == nullptr || out_response_len == nullptr)
        return failure_result(module_error("null response outputs"));
    *out_response_cbor = nullptr;
    *out_response_len = 0;
    if (module == nullptr) return failure_result(module_error("null module context"));
    if (method == nullptr) return failure_result(Failure(ErrorCode::MethodNotFound, "null method"));
    if (params_cbor == nullptr && params_len != 0)
        return failure_result(Failure(ErrorCode::InvalidParams, "null params with a length"));
    auto* ctx = reinterpret_cast<SharedContext<Base>*>(module);
    const std::string_view bare(method);
    return guarded_report(*ctx, bare, [&]() -> logos_result_t {
        auto response = route_fn(*ctx, bare, bytes_view(params_cbor, params_len));
        if (!response) return failure_result(std::move(response).error());
        auto stored = store_response(*response, out_response_cbor, out_response_len);
        wipe(*response);
        if (!stored) return failure_result(std::move(stored).error());
        return ok_result();
    });
}

// Validates request bytes, invokes handler, encodes and validates response bytes.
template <class Req, class Resp, class Base, class CallHandler>
inline Result<std::vector<std::uint8_t>> dispatch_method(SharedContext<Base>& ctx, schema::At req_at,
                                                         schema::At resp_at, bool sensitive_req, bool sensitive_resp,
                                                         std::span<const std::uint8_t> params,
                                                         CallHandler&& call_handler) {
    auto v = decode_payload(params);
    if (!v) return unexpected(to_failure(v.error()));
    std::vector<cbor::Value> path;
    if (!schema::validate(req_at, *v, path, sensitive_req)) {
        v->wipe_tree();
        Failure f(ErrorCode::InvalidParams);
        f.detail = invalid_params_detail(InvalidParamsReason::SchemaMismatch, path);
        return unexpected(std::move(f));
    }
    Req req = from_checked<Req>(*v);
    v->wipe_tree();
    Invocation inv(ctx.services);
    auto resp = call_handler(inv, req);
    if (!resp) return unexpected(std::move(resp).error());
    std::vector<std::uint8_t> out = encode_unchecked(*resp);
    cbor::DecodeOptions o;
    o.keep_invalid_utf8 = true;
    auto rv = cbor::decode(out, o);
    if (!rv) {
        wipe(out);
        return unexpected(module_error("the response does not match its schema"));
    }
    std::vector<cbor::Value> rpath;
    const bool ok = schema::validate(resp_at, *rv, rpath, sensitive_resp);
    rv->wipe_tree();
    if (!ok) {
        wipe(out);
        return unexpected(module_error("the response does not match its schema"));
    }
    return out;
}

// Encodes and validates a handler's response into a checked `cbor::Value` for typed `_CALL_` outputs.
template <class Resp>
inline Result<cbor::Value> encode_checked_value(const Resp& resp, schema::At resp_at, bool sensitive_resp) {
    std::vector<std::uint8_t> out = encode_unchecked(resp);
    cbor::DecodeOptions o;
    o.keep_invalid_utf8 = true;
    auto rv = cbor::decode(out, o);
    wipe(out);
    if (!rv) return unexpected(module_error("the response does not match its schema"));
    std::vector<cbor::Value> rpath;
    if (!schema::validate(resp_at, *rv, rpath, sensitive_resp)) {
        rv->wipe_tree();
        return unexpected(module_error("the response does not match its schema"));
    }
    return std::move(*rv);
}

// --- Iterative C <-> CBOR conversion runtime (INTERFACE §2.4, §4.5.1; I72) -----------------------

inline Result<void> check_convert_depth(std::size_t depth) {
    if (depth > cbor::kDefaultMaxDepth) {
        return unexpected(Failure(ErrorCode::InvalidParams, "a value nested deeper than the depth limit"));
    }
    return {};
}

inline Result<cbor::Value> c_in_text(const char* p) {
    if (p == nullptr) return unexpected(Failure(ErrorCode::InvalidParams, "a null text pointer"));
    return cbor::Value::text(std::string_view(p));
}

inline Result<std::size_t> c_in_counted(const void* p, std::size_t n) {
    if (n > kMaxTypedCount) return unexpected(Failure(ErrorCode::InvalidParams, "length or count past limit"));
    if (n > 0 && p == nullptr)
        return unexpected(Failure(ErrorCode::InvalidParams, "a null pointer with a nonzero length or count"));
    return n;
}

inline Result<cbor::Value> c_in_bytes(const std::uint8_t* p, std::size_t n) {
    auto len = c_in_counted(p, n);
    if (!len) return unexpected(std::move(len).error());
    if (*len == 0) return cbor::Value::bytes(std::span<const std::uint8_t>{});
    return cbor::Value::bytes(std::span<const std::uint8_t>(p, *len));
}

inline cbor::Value c_in_signed(std::int64_t x) {
    if (x >= 0) return cbor::Value::uint(static_cast<std::uint64_t>(x));
    return cbor::Value::nint(static_cast<std::uint64_t>(-(x + 1)));
}

template <class T>
inline T c_out_signed(const cbor::Value& v) noexcept {
    if (v.is(cbor::Kind::Uint)) return static_cast<T>(v.arg());
    return static_cast<T>(-1 - static_cast<std::int64_t>(v.arg()));
}

inline Result<cbor::Value> c_in_error_code(logos_error_code_t c) {
    const int n = static_cast<int>(c);
    if (n < 0) return unexpected(Failure(ErrorCode::InvalidParams, "negative error code"));
    return cbor::Value::uint(static_cast<std::uint64_t>(n));
}

inline cbor::Value c_in_literal(const schema::Lit& l) {
    switch (l.kind) {
        case cbor::Kind::Uint: return cbor::Value::uint(l.arg);
        case cbor::Kind::Nint: return cbor::Value::nint(l.arg);
        case cbor::Kind::Bool: return cbor::Value::boolean(l.arg != 0);
        case cbor::Kind::Text: return cbor::Value::text(l.text);
        default: return cbor::Value::uint(0);
    }
}

struct CInFrame;
struct COutFrame;

using CInStep = Result<bool> (*)(CInFrame& f, CInFrame& child);
using COutStep = Result<bool> (*)(CallArena& arena, COutFrame& f, COutFrame& child);

struct CInFrame {
    CInStep step = nullptr;
    const void* src = nullptr;
    cbor::Value* dst = nullptr;
    std::size_t depth = 0;
    std::size_t pc = 0;
    std::size_t idx = 0;
    std::size_t count = 0;
    const void* list_ptr = nullptr;
    cbor::Value* list_dst = nullptr;
};

struct COutFrame {
    COutStep step = nullptr;
    const cbor::Value* v = nullptr;
    void* dst = nullptr;
    std::size_t depth = 0;
    std::size_t pc = 0;
    std::size_t idx = 0;
    std::size_t count = 0;
    void* list_ptr = nullptr;
    const cbor::Value* cur = nullptr;
};

inline Result<cbor::Value> run_c_in(CInStep root_step, const void* src, std::size_t depth = 0) {
    cbor::Value root;
    std::vector<CInFrame> stack;
    stack.push_back(CInFrame{root_step, src, &root, depth, 0, 0, 0, nullptr, nullptr});
    while (!stack.empty()) {
        CInFrame child{};
        auto more = stack.back().step(stack.back(), child);
        if (!more) {
            root.wipe_tree();
            return unexpected(std::move(more).error());
        }
        if (*more)
            stack.push_back(child);
        else
            stack.pop_back();
    }
    return root;
}

inline Result<void> run_c_in_into(CInStep root_step, const void* src, cbor::Value& dst, std::size_t depth = 0) {
    std::vector<CInFrame> stack;
    stack.push_back(CInFrame{root_step, src, &dst, depth, 0, 0, 0, nullptr, nullptr});
    while (!stack.empty()) {
        CInFrame child{};
        auto more = stack.back().step(stack.back(), child);
        if (!more) {
            dst.wipe_tree();
            return unexpected(std::move(more).error());
        }
        if (*more)
            stack.push_back(child);
        else
            stack.pop_back();
    }
    return {};
}

inline Result<void> run_c_out(CallArena& arena, COutStep root_step, const cbor::Value& v, void* dst,
                              std::size_t depth = 0) {
    std::vector<COutFrame> stack;
    stack.push_back(COutFrame{root_step, &v, dst, depth, 0, 0, 0, nullptr, nullptr});
    while (!stack.empty()) {
        COutFrame child{};
        auto more = stack.back().step(arena, stack.back(), child);
        if (!more) return unexpected(std::move(more).error());
        if (*more)
            stack.push_back(child);
        else
            stack.pop_back();
    }
    return {};
}

// --- Common-schema C converters (`logos_types.h`) ------------------------------------------------

inline Result<bool> c_in_logos_bstr_size_0_t(CInFrame& f, CInFrame&) {
    *f.dst = cbor::Value::bytes(std::span<const std::uint8_t>{});
    return false;
}

inline Result<bool> c_out_logos_bstr_size_0_t(CallArena&, COutFrame& f, COutFrame&) {
    *static_cast<logos_bstr_size_0_t*>(f.dst) = logos_bstr_size_0_t{0};
    return false;
}

inline Result<bool> c_in_logos_tuple_size_0_t(CInFrame& f, CInFrame&) {
    if (auto d = check_convert_depth(f.depth); !d) return unexpected(std::move(d).error());
    *f.dst = cbor::Value::array({});
    return false;
}

inline Result<bool> c_out_logos_tuple_size_0_t(CallArena&, COutFrame& f, COutFrame&) {
    *static_cast<logos_tuple_size_0_t*>(f.dst) = logos_tuple_size_0_t{0};
    return false;
}

inline Result<bool> c_in_logos_error_detail_t(CInFrame& f, CInFrame&) {
    const auto& s = *static_cast<const logos_error_detail_t*>(f.src);
    auto b = c_in_bytes(s.data, s.len);
    if (!b) return unexpected(std::move(b).error());
    *f.dst = std::move(*b);
    return false;
}

inline Result<bool> c_out_logos_error_detail_t(CallArena& arena, COutFrame& f, COutFrame&) {
    auto& d = *static_cast<logos_error_detail_t*>(f.dst);
    if (auto r = arena.bytes(f.v->data(), d.data, d.len); !r) return unexpected(std::move(r).error());
    return false;
}

inline Result<bool> c_in_logos_schema_commitment_t(CInFrame& f, CInFrame&) {
    if (auto d = check_convert_depth(f.depth); !d) return unexpected(std::move(d).error());
    const auto& s = *static_cast<const logos_schema_commitment_t*>(f.src);
    auto cm = c_in_text(s.commitment_model);
    if (!cm) return unexpected(std::move(cm).error());
    auto hp = c_in_text(s.hash_profile);
    if (!hp) return unexpected(std::move(hp).error());
    auto hs = c_in_text(s.hash_suite);
    if (!hs) return unexpected(std::move(hs).error());
    std::vector<cbor::Entry> es;
    es.reserve(4);
    es.push_back(cbor::Entry{cbor::Value::text("commitment_model"), std::move(*cm)});
    es.push_back(cbor::Entry{cbor::Value::text("hash_profile"), std::move(*hp)});
    es.push_back(cbor::Entry{cbor::Value::text("hash_suite"), std::move(*hs)});
    es.push_back(
        cbor::Entry{cbor::Value::text("schema_root"), cbor::Value::bytes(std::span<const std::uint8_t>(s.schema_root, 32))});
    *f.dst = cbor::Value::map(std::move(es));
    return false;
}

inline Result<bool> c_out_logos_schema_commitment_t(CallArena& arena, COutFrame& f, COutFrame&) {
    auto& d = *static_cast<logos_schema_commitment_t*>(f.dst);
    auto cm = arena.text(f.v->find("commitment_model")->text_view());
    if (!cm) return unexpected(std::move(cm).error());
    auto hp = arena.text(f.v->find("hash_profile")->text_view());
    if (!hp) return unexpected(std::move(hp).error());
    auto hs = arena.text(f.v->find("hash_suite")->text_view());
    if (!hs) return unexpected(std::move(hs).error());
    d.commitment_model = *cm;
    d.hash_profile = *hp;
    d.hash_suite = *hs;
    std::memcpy(d.schema_root, f.v->find("schema_root")->data().data(), 32);
    return false;
}

inline Result<bool> c_in_logos_invalid_params_reason_t(CInFrame& f, CInFrame&) {
    const auto& s = *static_cast<const logos_invalid_params_reason_t*>(f.src);
    switch (s.kind) {
        case LOGOS_INVALID_PARAMS_REASON_ARM_0:
            *f.dst = cbor::Value::text(LOGOS_INVALID_PARAMS_REASON_ARM_0_LITERAL);
            return false;
        case LOGOS_INVALID_PARAMS_REASON_ARM_1:
            *f.dst = cbor::Value::text(LOGOS_INVALID_PARAMS_REASON_ARM_1_LITERAL);
            return false;
        case LOGOS_INVALID_PARAMS_REASON_ARM_2:
            *f.dst = cbor::Value::text(LOGOS_INVALID_PARAMS_REASON_ARM_2_LITERAL);
            return false;
        case LOGOS_INVALID_PARAMS_REASON_ARM_3:
            *f.dst = cbor::Value::text(LOGOS_INVALID_PARAMS_REASON_ARM_3_LITERAL);
            return false;
        default:
            return unexpected(Failure(ErrorCode::InvalidParams, "invalid logos_invalid_params_reason_t discriminant"));
    }
}

inline Result<bool> c_out_logos_invalid_params_reason_t(CallArena&, COutFrame& f, COutFrame&) {
    auto& d = *static_cast<logos_invalid_params_reason_t*>(f.dst);
    const std::string_view t = f.v->text_view();
    if (t == LOGOS_INVALID_PARAMS_REASON_ARM_0_LITERAL)
        d.kind = LOGOS_INVALID_PARAMS_REASON_ARM_0;
    else if (t == LOGOS_INVALID_PARAMS_REASON_ARM_1_LITERAL)
        d.kind = LOGOS_INVALID_PARAMS_REASON_ARM_1;
    else if (t == LOGOS_INVALID_PARAMS_REASON_ARM_2_LITERAL)
        d.kind = LOGOS_INVALID_PARAMS_REASON_ARM_2;
    else
        d.kind = LOGOS_INVALID_PARAMS_REASON_ARM_3;
    return false;
}

inline Result<bool> c_in_logos_invalid_params_path_segment_t(CInFrame& f, CInFrame&) {
    const auto& s = *static_cast<const logos_invalid_params_path_segment_t*>(f.src);
    switch (s.kind) {
        case LOGOS_INVALID_PARAMS_PATH_SEGMENT_ARM_0: {
            auto t = c_in_text(s.value.arm_0);
            if (!t) return unexpected(std::move(t).error());
            *f.dst = std::move(*t);
            return false;
        }
        case LOGOS_INVALID_PARAMS_PATH_SEGMENT_ARM_1:
            *f.dst = cbor::Value::uint(s.value.arm_1);
            return false;
        default:
            return unexpected(
                Failure(ErrorCode::InvalidParams, "invalid logos_invalid_params_path_segment_t discriminant"));
    }
}

inline Result<bool> c_out_logos_invalid_params_path_segment_t(CallArena& arena, COutFrame& f, COutFrame&) {
    auto& d = *static_cast<logos_invalid_params_path_segment_t*>(f.dst);
    if (f.v->is(cbor::Kind::Text)) {
        auto t = arena.text(f.v->text_view());
        if (!t) return unexpected(std::move(t).error());
        d.kind = LOGOS_INVALID_PARAMS_PATH_SEGMENT_ARM_0;
        d.value.arm_0 = *t;
    } else {
        d.kind = LOGOS_INVALID_PARAMS_PATH_SEGMENT_ARM_1;
        d.value.arm_1 = f.v->arg();
    }
    return false;
}

inline Result<bool> c_in_logos_invalid_params_detail_t(CInFrame& f, CInFrame&) {
    if (auto d = check_convert_depth(f.depth); !d) return unexpected(std::move(d).error());
    const auto& s = *static_cast<const logos_invalid_params_detail_t*>(f.src);
    std::vector<cbor::Entry> es;
    cbor::Value reason_val;
    if (auto r = run_c_in_into(&c_in_logos_invalid_params_reason_t, &s.reason, reason_val, f.depth + 1); !r)
        return unexpected(std::move(r).error());
    es.push_back(cbor::Entry{cbor::Value::text("reason"), std::move(reason_val)});
    if (s.has_path) {
        if (auto d = check_convert_depth(f.depth + 1); !d) return unexpected(std::move(d).error());
        auto n = c_in_counted(s.path, s.path_count);
        if (!n) return unexpected(std::move(n).error());
        std::vector<cbor::Value> segs(*n);
        for (std::size_t i = 0; i < *n; ++i) {
            if (auto r = run_c_in_into(&c_in_logos_invalid_params_path_segment_t, &s.path[i], segs[i], f.depth + 2); !r)
                return unexpected(std::move(r).error());
        }
        es.push_back(cbor::Entry{cbor::Value::text("path"), cbor::Value::array(std::move(segs))});
    }
    *f.dst = cbor::Value::map(std::move(es));
    return false;
}

inline Result<bool> c_out_logos_invalid_params_detail_t(CallArena& arena, COutFrame& f, COutFrame&) {
    auto& d = *static_cast<logos_invalid_params_detail_t*>(f.dst);
    if (auto r = run_c_out(arena, &c_out_logos_invalid_params_reason_t, *f.v->find("reason"), &d.reason, f.depth + 1);
        !r)
        return unexpected(std::move(r).error());
    if (const cbor::Value* p = f.v->find("path")) {
        d.has_path = true;
        const auto& items = p->items();
        auto arr = arena.list<logos_invalid_params_path_segment_t>(items.size());
        if (!arr) return unexpected(std::move(arr).error());
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (auto r =
                    run_c_out(arena, &c_out_logos_invalid_params_path_segment_t, items[i], &(*arr)[i], f.depth + 2);
                !r)
                return unexpected(std::move(r).error());
        }
        d.path = *arr;
        d.path_count = items.size();
    } else {
        d.has_path = false;
        d.path = nullptr;
        d.path_count = 0;
    }
    return false;
}

}  // namespace provider

LOGOS_SDK_END

#endif  // LOGOS_SDK_PROVIDER_HPP
