// tests/c3/test_provider.cpp: C3 shared-mode provider integration tests + tuner config hex helper +
// `lcn-conform vectors` (request & response) byte-for-byte verifier.
//
// Usage:
//   test_provider --print-tuner-config
//   test_provider <meter_lib> <tuner_lib> [vectors.cbor]
#include <logos/sdk/sdk.hpp>

#include "conform_probe_module.hpp"
#include "coverage_module.hpp"
#include "meter_module.hpp"
#include "sensor_module.hpp"
#include "shapes_module.hpp"
#include "tuner_module.hpp"

#include <dlfcn.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace logos::sdk;

int g_failures = 0;

void check(bool cond, std::string_view msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++g_failures;
    }
}

std::string to_hex(std::span<const std::uint8_t> bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (std::uint8_t b : bytes) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0f]);
    }
    return out;
}

std::vector<std::uint8_t> build_config_input(const std::array<std::uint8_t, 32>& schema_root,
                                             const std::array<std::uint8_t, 32>& subtree_root,
                                             std::span<const std::uint8_t> value_bytes, std::uint64_t revision) {
    std::vector<cbor::Entry> commit;
    commit.push_back(
        {cbor::Value::text("commitment_model"), cbor::Value::text(LOGOS_SCHEMA_COMMITMENT_COMMITMENT_MODEL_LITERAL)});
    commit.push_back({cbor::Value::text("hash_profile"), cbor::Value::text(LOGOS_SCHEMA_COMMITMENT_HASH_PROFILE_LITERAL)});
    commit.push_back({cbor::Value::text("hash_suite"), cbor::Value::text(LOGOS_SCHEMA_COMMITMENT_HASH_SUITE_LITERAL)});
    commit.push_back({cbor::Value::text("schema_root"), cbor::Value::bytes(schema_root)});
    commit.push_back({cbor::Value::text("schema_subtree_root"), cbor::Value::bytes(subtree_root)});

    std::vector<cbor::Entry> env;
    env.push_back({cbor::Value::text("schema_commitment"), cbor::Value::map(std::move(commit))});
    env.push_back({cbor::Value::text("value"), cbor::Value::bytes(value_bytes)});
    env.push_back({cbor::Value::text("value_revision"), cbor::Value::uint(revision)});
    return cbor::encode(cbor::Value::map(std::move(env)));
}

std::vector<std::uint8_t> valid_tuner_config_bytes(std::string station = "jazz", std::uint32_t volume = 7u,
                                                   std::uint64_t revision = 42u) {
    ::tuner::Config cfg;
    cfg.station = std::move(station);
    cfg.volume = volume;
    const std::vector<std::uint8_t> val = encode_unchecked(cfg);
    return build_config_input(gen::desc_tuner_module::configuration_roots.schema_root,
                              gen::desc_tuner_module::configuration_roots.subtree_root, val, revision);
}

// --- Fake host runtime bindings ------------------------------------------------------------------

struct FakeRc {
    int dummy = 1;
    int any_op_calls = 0;
};

logos_result_t rc_call(const logos_runtime_control_binding_t* b, const char*, const std::uint8_t*, std::size_t,
                       std::uint8_t**, std::size_t*) {
    ++static_cast<FakeRc*>(b->state)->any_op_calls;
    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
}
void rc_release_resp(const logos_runtime_control_binding_t* b, std::uint8_t*, std::size_t) {
    ++static_cast<FakeRc*>(b->state)->any_op_calls;
}
logos_result_t rc_subscribe(const logos_runtime_control_binding_t* b, const char*, logos_event_handler_t, void*,
                            logos_subscription_id_t*) {
    ++static_cast<FakeRc*>(b->state)->any_op_calls;
    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
}
logos_result_t rc_unsubscribe(const logos_runtime_control_binding_t* b, logos_subscription_id_t) {
    ++static_cast<FakeRc*>(b->state)->any_op_calls;
    return logos_result_t{LOGOS_OK, nullptr, nullptr, 0};
}
logos_result_t rc_materialize(const logos_runtime_control_binding_t* b, const char*, const std::uint8_t[32],
                              const std::uint8_t*, std::size_t, logos_route_handle_t*) {
    ++static_cast<FakeRc*>(b->state)->any_op_calls;
    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
}
logos_result_t rc_connect_remote(const logos_runtime_control_binding_t* b, const std::uint8_t*, std::size_t,
                                 const std::uint8_t[32], logos_runtime_control_binding_t*, std::uint64_t*) {
    ++static_cast<FakeRc*>(b->state)->any_op_calls;
    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
}
void rc_release(logos_runtime_control_binding_t* b) { ++static_cast<FakeRc*>(b->state)->any_op_calls; }
logos_result_t rc_prepare_call(const logos_runtime_control_binding_t* b, const char*, const std::uint8_t*, std::size_t,
                               const logos_async_options_t*, const logos_async_callbacks_t*, logos_async_call_t*) {
    ++static_cast<FakeRc*>(b->state)->any_op_calls;
    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
}
logos_result_t rc_observe_sub_end(const logos_runtime_control_binding_t* b, logos_subscription_end_handler_t, void*) {
    ++static_cast<FakeRc*>(b->state)->any_op_calls;
    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
}

logos_runtime_control_vtable_t make_rc_vtable(const std::array<std::uint8_t, 32>& root) {
    logos_runtime_control_vtable_t v{};
    v.abi_version = kRuntimeControlVtableAbiVersion;
    v.struct_size = sizeof(logos_runtime_control_vtable_t);
    std::memcpy(v.schema_root, root.data(), 32);
    v.call = rc_call;
    v.release_response = rc_release_resp;
    v.subscribe = rc_subscribe;
    v.unsubscribe = rc_unsubscribe;
    v.materialize_route = rc_materialize;
    v.connect_remote = rc_connect_remote;
    v.release = rc_release;
    v.prepare_call = rc_prepare_call;
    v.observe_subscription_end = rc_observe_sub_end;
    return v;
}

static const logos_runtime_control_vtable_t kRcVtable =
    make_rc_vtable(gen::desc_meter_module::expected_rc_schema_root);

struct FakeHost {
    FakeRc rc_state;
    logos_runtime_control_vtable_t rc_vtable = kRcVtable;
    logos_runtime_control_binding_t rc{&rc_vtable, &rc_state};
    bool cancelled = false;
    bool admission_caller = false;
    int pub_count = 0;
    std::string last_pub_event;
    std::vector<std::uint8_t> last_pub_data;
    int scoped_pub_count = 0;
    std::string last_scoped_event;
    std::vector<std::uint8_t> last_scoped_data;
    logos_invocation_context_t inv_ctx{};
};

logos_result_t fake_inv_caller(const logos_invocation_context_t* c, logos_caller_view_t* out) {
    const auto* h = static_cast<const FakeHost*>(c->state);
    static const char kRt[] = "rt-test";
    static const char kMod[] = "caller-mod";
    if (h->admission_caller) {
        out->kind = LOGOS_CALLER_ADMISSION;
        out->value.admission.target_runtime =
            logos_utf8_view_t{reinterpret_cast<const std::uint8_t*>(kRt), sizeof(kRt) - 1};
        for (std::size_t i = 0; i < 32; ++i) out->value.admission.admission_id[i] = static_cast<std::uint8_t>(0xa0 + i);
        return logos_result_t{LOGOS_OK, nullptr, nullptr, 0};
    }
    out->kind = LOGOS_CALLER_MODULE;
    out->value.module.runtime_instance_id =
        logos_utf8_view_t{reinterpret_cast<const std::uint8_t*>(kRt), sizeof(kRt) - 1};
    out->value.module.module_instance_id =
        logos_utf8_view_t{reinterpret_cast<const std::uint8_t*>(kMod), sizeof(kMod) - 1};
    return logos_result_t{LOGOS_OK, nullptr, nullptr, 0};
}

bool fake_inv_cancelled(const logos_invocation_context_t* c) {
    const auto* h = static_cast<const FakeHost*>(c->state);
    return h->cancelled;
}

logos_result_t fake_inv_publish(const logos_invocation_context_t* c, const char* event_id, const std::uint8_t* data,
                                std::size_t len) {
    auto* h = static_cast<FakeHost*>(c->state);
    ++h->scoped_pub_count;
    h->last_scoped_event = event_id ? event_id : "";
    h->last_scoped_data.assign(data, data + len);
    return logos_result_t{LOGOS_OK, nullptr, nullptr, 0};
}

static const logos_invocation_context_vtable_t kInvVtable = {
    kInvocationContextAbiVersion,
    sizeof(logos_invocation_context_vtable_t),
    fake_inv_caller,
    fake_inv_cancelled,
    fake_inv_publish,
};

const logos_invocation_context_t* fake_current_inv(void* state) {
    auto* h = static_cast<FakeHost*>(state);
    h->inv_ctx.vtable = &kInvVtable;
    h->inv_ctx.state = h;
    return &h->inv_ctx;
}

logos_error_code_t fake_publish(void* user_data, const char* event_id, const std::uint8_t* data, std::size_t len) {
    auto* h = static_cast<FakeHost*>(user_data);
    ++h->pub_count;
    h->last_pub_event = event_id ? event_id : "";
    h->last_pub_data.assign(data, data + len);
    return LOGOS_OK;
}

logos_module_init_input_t make_init(FakeHost& h, const char* state_dir, const std::vector<std::uint8_t>* cfg) {
    logos_module_init_input_t in{};
    in.abi_version = kModuleInitAbiVersion;
    in.struct_size = sizeof(logos_module_init_input_t);
    in.state_dir = state_dir;
    in.runtime_control = &h.rc;
    in.publish = fake_publish;
    in.publish_user_data = &h;
    if (cfg != nullptr && !cfg->empty()) {
        in.configuration_cbor = cfg->data();
        in.configuration_cbor_len = cfg->size();
    }
    in.invocation_access.state = &h;
    in.invocation_access.current = fake_current_inv;
    return in;
}

template <class Fn>
Fn load_sym(void* dl, const char* name) {
    void* p = dlsym(dl, name);
    check(p != nullptr, std::string("missing symbol ") + name);
    Fn fn{};
    static_assert(sizeof(fn) == sizeof(p));
    std::memcpy(&fn, &p, sizeof(fn));
    return fn;
}

using InitFn = logos_result_t (*)(const logos_module_init_input_t*, logos_module_context_t**);
using DestroyFn = void (*)(logos_module_context_t*);
using ApplyCfgFn = logos_result_t (*)(logos_module_context_t*, const std::uint8_t*, std::size_t);
using FreeFn = void (*)(logos_module_context_t*, void*);
using DispatchFn = logos_result_t (*)(logos_module_context_t*, const char*, const std::uint8_t*, std::size_t,
                                      std::uint8_t**, std::size_t*);

void test_tuner(const char* path) {
    void* dl = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    check(dl != nullptr, std::string("dlopen tuner failed: ") + (dlerror() ? dlerror() : ""));
    if (!dl) return;

    auto init_fn = load_sym<InitFn>(dl, "logos_tuner_module_MODULE_init");
    auto destroy_fn = load_sym<DestroyFn>(dl, "logos_tuner_module_MODULE_destroy");
    auto apply_fn = load_sym<ApplyCfgFn>(dl, "logos_tuner_module_MODULE_apply_configuration");
    auto free_fn = load_sym<FreeFn>(dl, "logos_tuner_module_MODULE_free");
    auto dispatch_fn = load_sym<DispatchFn>(dl, "logos_tuner_module_MODULE_dispatch");
    auto call_now = load_sym<logos_radio_Now_FN_t>(dl, "logos_tuner_module_CALL_radio_Now");

    FakeHost host;
    logos_module_context_t* ctx = nullptr;

    // 1. Missing config -> INVALID_PARAMS
    {
        auto in = make_init(host, nullptr, nullptr);
        auto r = init_fn(&in, &ctx);
        check(r.code == LOGOS_ERR_INVALID_PARAMS && ctx == nullptr, "tuner init without config");
    }

    // 1b. Flipped byte in RC vtable schema_root -> VERSION_MISMATCH, null ctx, zero RC calls (INTERFACE §5.2)
    {
        FakeHost bad_rc_host;
        bad_rc_host.rc_vtable.schema_root[0] ^= 0x01;
        auto bytes = valid_tuner_config_bytes();
        auto in = make_init(bad_rc_host, nullptr, &bytes);
        ctx = reinterpret_cast<logos_module_context_t*>(0x1);
        auto r = init_fn(&in, &ctx);
        check(r.code == LOGOS_ERR_VERSION_MISMATCH && ctx == nullptr && bad_rc_host.rc_state.any_op_calls == 0,
              "tuner init flipped rc schema_root");
        ctx = nullptr;
    }

    // 2. Wrong schema_root -> VERSION_MISMATCH
    {
        auto bad_root = gen::desc_tuner_module::configuration_roots.schema_root;
        bad_root[0] ^= 0xff;
        ::tuner::Config cfg;
        cfg.station = "jazz";
        cfg.volume = 1;
        auto val = encode_unchecked(cfg);
        auto bytes = build_config_input(bad_root, gen::desc_tuner_module::configuration_roots.subtree_root, val, 1);
        auto in = make_init(host, nullptr, &bytes);
        auto r = init_fn(&in, &ctx);
        check(r.code == LOGOS_ERR_VERSION_MISMATCH && ctx == nullptr, "tuner init wrong schema_root");
    }

    // 3. Wrong subtree_root -> VERSION_MISMATCH
    {
        auto bad_sub = gen::desc_tuner_module::configuration_roots.subtree_root;
        bad_sub[0] ^= 0xff;
        ::tuner::Config cfg;
        cfg.station = "jazz";
        cfg.volume = 1;
        auto val = encode_unchecked(cfg);
        auto bytes = build_config_input(gen::desc_tuner_module::configuration_roots.schema_root, bad_sub, val, 1);
        auto in = make_init(host, nullptr, &bytes);
        auto r = init_fn(&in, &ctx);
        check(r.code == LOGOS_ERR_VERSION_MISMATCH && ctx == nullptr, "tuner init wrong subtree_root");
    }

    // 4. Invalid config value (empty station) -> INVALID_PARAMS + configuration-schema-mismatch at ["station"]
    {
        ::tuner::Config cfg;
        cfg.station = "";
        cfg.volume = 5;
        auto val = encode_unchecked(cfg);
        auto bytes = build_config_input(gen::desc_tuner_module::configuration_roots.schema_root,
                                        gen::desc_tuner_module::configuration_roots.subtree_root, val, 1);
        auto in = make_init(host, nullptr, &bytes);
        auto r = init_fn(&in, &ctx);
        const auto want_det = invalid_params_detail(InvalidParamsReason::ConfigurationSchemaMismatch,
                                                    std::vector<PathSegment>{PathSegment::of_key("station")});
        check(r.code == LOGOS_ERR_INVALID_PARAMS && ctx == nullptr, "tuner init invalid station");
        check(r.detail != nullptr && r.detail_len == want_det.size() &&
                  std::memcmp(r.detail, want_det.data(), want_det.size()) == 0,
              "tuner init invalid station detail exact match");
    }

    // 5. Module factory refusal ("broken") -> MODULE_ERROR
    {
        auto bytes = valid_tuner_config_bytes("broken", 5, 1);
        auto in = make_init(host, nullptr, &bytes);
        auto r = init_fn(&in, &ctx);
        check(r.code == LOGOS_ERR_MODULE && ctx == nullptr, "tuner init broken station refused");
    }

    // 6. Valid init -> OK, dispatch `now`, live apply_configuration, refusal rollback, typed call
    {
        auto bytes = valid_tuner_config_bytes("jazz", 7, 42);
        auto in = make_init(host, nullptr, &bytes);
        auto r = init_fn(&in, &ctx);
        check(r.code == LOGOS_OK && ctx != nullptr, "tuner valid init");

        auto check_now = [&](std::string_view want_station, std::uint32_t want_vol, std::uint64_t want_rev,
                             std::uint64_t want_applied) {
            const std::uint8_t empty_map[1] = {0xa0};
            std::uint8_t* out_buf = nullptr;
            std::size_t out_len = 0;
            auto dr = dispatch_fn(ctx, "now", empty_map, sizeof(empty_map), &out_buf, &out_len);
            check(dr.code == LOGOS_OK && out_buf != nullptr && out_len > 0, "tuner now dispatch ok");
            if (dr.code == LOGOS_OK && out_buf != nullptr) {
                auto dec = decode<::radio::Now_response>(std::span<const std::uint8_t>(out_buf, out_len));
                check(dec.has_value(), "tuner now decode ok");
                if (dec) {
                    check(dec->station == want_station, "tuner now station match");
                    check(dec->volume == want_vol, "tuner now volume match");
                    check(dec->revision == want_rev, "tuner now revision match");
                    check(dec->applied == want_applied, "tuner now applied match");
                }
                free_fn(ctx, out_buf);
            }
        };

        check_now("jazz", 7, 42, 0);

        // Live apply_configuration update
        auto rock = valid_tuner_config_bytes("rock", 11, 43);
        check(apply_fn(ctx, rock.data(), rock.size()).code == LOGOS_OK, "tuner apply_configuration rock");
        check_now("rock", 11, 42, 1);

        // Live apply_configuration refusal leaves previous state intact
        auto refuse = valid_tuner_config_bytes("refuse", 99, 44);
        check(apply_fn(ctx, refuse.data(), refuse.size()).code == LOGOS_ERR_MODULE, "tuner apply_configuration refuse");
        check_now("rock", 11, 42, 1);

        // Live apply_configuration schema mismatch leaves previous state intact
        {
            ::tuner::Config bad;
            bad.station = "";
            bad.volume = 1;
            auto val = encode_unchecked(bad);
            auto bad_bytes = build_config_input(gen::desc_tuner_module::configuration_roots.schema_root,
                                                gen::desc_tuner_module::configuration_roots.subtree_root, val, 45);
            auto ar = apply_fn(ctx, bad_bytes.data(), bad_bytes.size());
            check(ar.code == LOGOS_ERR_INVALID_PARAMS && ar.detail != nullptr && ar.detail_len > 0,
                  "tuner apply_configuration invalid config");
            check_now("rock", 11, 42, 1);
        }

        // Live apply_configuration wrong root -> VERSION_MISMATCH
        {
            auto bad_root = gen::desc_tuner_module::configuration_roots.schema_root;
            bad_root[31] ^= 0x01;
            ::tuner::Config cfg;
            cfg.station = "pop";
            cfg.volume = 3;
            auto val = encode_unchecked(cfg);
            auto bytes_wr = build_config_input(bad_root, gen::desc_tuner_module::configuration_roots.subtree_root, val, 46);
            check(apply_fn(ctx, bytes_wr.data(), bytes_wr.size()).code == LOGOS_ERR_VERSION_MISMATCH,
                  "tuner apply_configuration wrong root");
            check_now("rock", 11, 42, 1);
        }

        // Typed _CALL_radio_Now with verbose = true
        {
            logos_response_owner_t owner{};
            std::uint64_t applied = 0, revision = 0;
            bool has_band = false;
            logos_radio_Band_t band{};
            const char* station = nullptr;
            std::uint32_t volume = 0;
            auto cr = call_now(ctx, &owner, true, true, &applied, &has_band, &band, &revision, &station, &volume);
            check(cr.code == LOGOS_OK, "tuner typed now ok");
            check(applied == 1 && revision == 42 && volume == 11 && station != nullptr &&
                      std::string_view(station) == "rock",
                  "tuner typed now fields match");
            check(has_band && band.kind == LOGOS_ARM_radio_Band_CASE_Fm, "tuner typed now verbose band == Fm");
            if (owner.release) owner.release(owner.state);
        }

        destroy_fn(ctx);
    }

    dlclose(dl);
}

void test_meter(const char* path) {
    void* dl = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    check(dl != nullptr, std::string("dlopen meter failed: ") + (dlerror() ? dlerror() : ""));
    if (!dl) return;

    auto init_fn = load_sym<InitFn>(dl, "logos_meter_module_MODULE_init");
    auto destroy_fn = load_sym<DestroyFn>(dl, "logos_meter_module_MODULE_destroy");
    auto free_fn = load_sym<FreeFn>(dl, "logos_meter_module_MODULE_free");
    auto dispatch_fn = load_sym<DispatchFn>(dl, "logos_meter_module_MODULE_dispatch");

    FakeHost host;
    logos_module_context_t* ctx = nullptr;

    // 1. Unconfigured module rejects non-empty config -> INVALID_PARAMS
    {
        auto cfg = valid_tuner_config_bytes();
        auto in = make_init(host, nullptr, &cfg);
        auto r = init_fn(&in, &ctx);
        check(r.code == LOGOS_ERR_INVALID_PARAMS && ctx == nullptr, "meter init rejects config");
    }

    // 2. state_dir "/refuse" -> MODULE_ERROR
    {
        auto in = make_init(host, "/refuse", nullptr);
        auto r = init_fn(&in, &ctx);
        check(r.code == LOGOS_ERR_MODULE && ctx == nullptr, "meter init /refuse");
    }

    // 2b. Flipped byte in RC vtable schema_root -> VERSION_MISMATCH, null ctx, zero RC calls (INTERFACE §5.2)
    {
        FakeHost bad_rc_host;
        bad_rc_host.rc_vtable.schema_root[31] ^= 0x80;
        auto in = make_init(bad_rc_host, "/tmp/alpha", nullptr);
        ctx = reinterpret_cast<logos_module_context_t*>(0x1);
        auto r = init_fn(&in, &ctx);
        check(r.code == LOGOS_ERR_VERSION_MISMATCH && ctx == nullptr && bad_rc_host.rc_state.any_op_calls == 0,
              "meter init flipped rc schema_root");
        ctx = nullptr;
    }

    // 3. Valid init with state_dir "/tmp/alpha"
    {
        auto in = make_init(host, "/tmp/alpha", nullptr);
        auto r = init_fn(&in, &ctx);
        check(r.code == LOGOS_OK && ctx != nullptr, "meter valid init");

        auto call_read = [&](std::uint32_t ch, ::meter::Read_response* out_resp) -> logos_result_t {
            ::meter::Read_request req{ch};
            auto params = encode_unchecked(req);
            std::uint8_t* out_buf = nullptr;
            std::size_t out_len = 0;
            logos_result_t dr = dispatch_fn(ctx, "read", params.data(), params.size(), &out_buf, &out_len);
            if (dr.code == LOGOS_OK && out_buf != nullptr) {
                if (out_resp != nullptr) {
                    auto dec = decode<::meter::Read_response>(std::span<const std::uint8_t>(out_buf, out_len));
                    check(dec.has_value(), "meter read response decodes");
                    if (dec) *out_resp = std::move(*dec);
                }
                free_fn(ctx, out_buf);
            }
            return dr;
        };

        // ch 4
        ::meter::Read_response resp;
        check(call_read(4, &resp).code == LOGOS_OK && resp.label == "ch4" && resp.reading.value == 40, "meter ch 4");

        // ch 13 -> MODULE_ERROR with message
        auto r13 = call_read(13, nullptr);
        check(r13.code == LOGOS_ERR_MODULE && r13.message != nullptr && std::string_view(r13.message) == "channel thirteen",
              "meter ch 13 error");

        // ch 14 -> bad response schema rejected as MODULE_ERROR
        auto r14 = call_read(14, nullptr);
        check(r14.code == LOGOS_ERR_MODULE, "meter ch 14 invalid response rejected");

        // ch 15 -> publish callback
        check(call_read(15, &resp).code == LOGOS_OK && host.pub_count == 1 &&
                  host.last_pub_event == "meter.changed_event",
              "meter ch 15 publish");

        // ch 16 -> invalid ErrorCode::Ok normalized to MODULE_ERROR without diagnostics
        auto r16 = call_read(16, nullptr);
        check(r16.code == LOGOS_ERR_MODULE && r16.message == nullptr && r16.detail == nullptr && r16.detail_len == 0,
              "meter ch 16 normalized ok failure");

        // ch 17 -> caller + scoped publish
        check(call_read(17, &resp).code == LOGOS_OK && resp.label == "caller-mod" && host.scoped_pub_count == 1 &&
                  host.last_scoped_event == "meter.changed_event",
              "meter ch 17 caller + scoped publish");

        // ch 18 -> is_cancelled false then true
        host.cancelled = false;
        check(call_read(18, &resp).code == LOGOS_OK && resp.label == "active", "meter ch 18 not cancelled");
        host.cancelled = true;
        check(call_read(18, &resp).code == LOGOS_OK && resp.label == "cancelled", "meter ch 18 cancelled");
        host.cancelled = false;

        // ch 20 -> state_dir basename
        check(call_read(20, &resp).code == LOGOS_OK && resp.label == "alpha" && resp.reading.value >= 1,
              "meter ch 20 state_dir basename");

        // Non-opting provider rejects LOGOS_CALLER_ADMISSION with MODULE_ERROR (INTERFACE §2.6)
        host.admission_caller = true;
        check(call_read(4, &resp).code == LOGOS_ERR_MODULE, "meter rejects LOGOS_CALLER_ADMISSION on ordinary method");
        check(call_read(17, &resp).code == LOGOS_ERR_MODULE, "meter rejects LOGOS_CALLER_ADMISSION on caller() method");
        host.admission_caller = false;

        // free(ctx, nullptr) is a safe no-op
        free_fn(ctx, nullptr);

        destroy_fn(ctx);
    }

    dlclose(dl);
}

// Lookup schema node for a (contract, method, side) pair in our generated tables.
schema::At lookup_vector_at(std::string_view contract, std::string_view meth, std::string_view side, bool& sensitive) {
    sensitive = false;
    const bool is_req = (side == "request");
    if (contract == "meter_module" && meth == "read") {
        return is_req ? gen::Codec<::meter::Read_request>::at() : gen::Codec<::meter::Read_response>::at();
    }
    if (contract == "sensor_module") {
        if (meth == "configure")
            return is_req ? gen::Codec<::sensor::control::Configure_request>::at()
                          : gen::Codec<::sensor::control::Configure_response>::at();
        if (meth == "snapshot")
            return is_req ? gen::Codec<::metrics_provider::Snapshot_request>::at()
                          : gen::Codec<::metrics_provider::Snapshot_response>::at();
    }
    if (contract == "shapes_module") {
        if (meth == "reflect")
            return is_req ? gen::Codec<::shapes::Reflect_request>::at() : gen::Codec<::shapes::Reflect_response>::at();
        if (meth == "pick")
            return is_req ? gen::Codec<::shapes::Pick_request>::at() : gen::Codec<::shapes::Pick_response>::at();
        if (meth == "ping")
            return is_req ? gen::Codec<::shapes::Ping_request>::at() : gen::Codec<::shapes::Ping_response>::at();
    }
    if (contract == "coverage_module" && meth == "mark") {
        return is_req ? gen::Codec<::coverage::Mark_request>::at() : gen::Codec<::coverage::Mark_response>::at();
    }
    if (contract == "conform_probe_module") {
        if (meth == "capabilities")
            return is_req ? gen::Codec<::conform_probe::Capabilities_request>::at()
                          : gen::Codec<::conform_probe::Capabilities_response>::at();
        if (meth == "lane_job")
            return is_req ? gen::Codec<::conform_probe::Lane_job_request>::at()
                          : gen::Codec<::conform_probe::Lane_job_response>::at();
    }
    return schema::At{};
}

void verify_vectors_cbor(const char* path) {
    std::ifstream ifs(path, std::ios::binary);
    check(ifs.good(), std::string("open vectors.cbor: ") + path);
    if (!ifs) return;
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    auto decoded = cbor::decode(raw);
    check(decoded.has_value() && decoded->is(cbor::Kind::Array), "decode vectors.cbor array");
    if (!decoded || !decoded->is(cbor::Kind::Array)) return;

    std::size_t checked = 0;
    for (const cbor::Value& item : decoded->items()) {
        const auto* c_contract = item.find("contract");
        const auto* c_method = item.find("method");
        const auto* c_side = item.find("side");
        const auto* c_name = item.find("name");
        const auto* c_cbor = item.find("cbor");
        const auto* c_code = item.find("expected_code");
        const auto* c_det = item.find("expected_detail");
        if (!c_contract || !c_method || !c_side || !c_name || !c_cbor || !c_code || !c_det) {
            check(false, "malformed vector entry");
            continue;
        }
        bool sensitive = false;
        const schema::At at = lookup_vector_at(c_contract->text_view(), c_method->text_view(), c_side->text_view(), sensitive);
        if (at.doc == nullptr) continue;  // e.g. ledger_module (not in C3 module list)

        const bool is_req = (c_side->text_view() == "request");
        const ErrorCode err_code = is_req ? ErrorCode::InvalidParams : ErrorCode::Module;
        ErrorCode got_code = ErrorCode::Ok;
        std::vector<std::uint8_t> got_det;

        auto pv = decode_payload(c_cbor->data(), err_code);
        if (!pv) {
            Failure f = to_failure(pv.error());
            got_code = f.code;
            got_det = f.detail;
        } else {
            std::vector<cbor::Value> vpath;
            if (!schema::validate(at, *pv, vpath, sensitive)) {
                got_code = err_code;
                if (is_req) got_det = invalid_params_detail(InvalidParamsReason::SchemaMismatch, vpath);
            }
            pv->wipe_tree();
        }

        const auto want_code = static_cast<ErrorCode>(c_code->arg());
        const auto want_det = c_det->data();
        const std::string tag = std::string(c_contract->text_view()) + "." + std::string(c_method->text_view()) +
                                "/" + std::string(c_side->text_view()) + ":" + std::string(c_name->text_view());
        check(got_code == want_code, "vector code mismatch for " + tag);
        check(got_det.size() == want_det.size() &&
                  (got_det.empty() || std::memcmp(got_det.data(), want_det.data(), got_det.size()) == 0),
              "vector detail mismatch for " + tag + " got=" + to_hex(got_det) + " want=" + to_hex(want_det));
        ++checked;
    }
    check(checked >= 50, "expected >= 50 vectors checked from lcn-conform vectors");
    std::cout << "ok   lcn-conform vectors cross-check: " << checked << " request+response vectors matched byte-for-byte\n";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--print-tuner-config") {
        std::cout << to_hex(valid_tuner_config_bytes()) << "\n";
        return 0;
    }
    if (argc < 3) {
        std::cerr << "usage: test_provider --print-tuner-config | test_provider <meter_lib> <tuner_lib> [vectors.cbor]\n";
        return 2;
    }
    test_tuner(argv[2]);
    test_meter(argv[1]);
    if (argc >= 4) verify_vectors_cbor(argv[3]);
    if (g_failures > 0) {
        std::cerr << "FAILED: " << g_failures << " check(s)\n";
        return 1;
    }
    std::cout << "ok   C3 provider integration tests passed (tuner config/live-apply + meter runtime)\n";
    return 0;
}
