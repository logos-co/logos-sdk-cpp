// tests/test_c5_lease.cpp: the route lease (`RouteLease`; logos-sdk-common docs/ROUTE-LEASE.md, Basecamp step 12).
//
// A Runtime Control mock answers `establish_route`, `renew_route` and `close_route` on a clock the test moves: a
// route ends at its `expires_at`, after which a renewal is refused with NOT_AUTHORISED (RUNTIME l.3094), and each
// materialization is a handle of its own. Proves:
// - R2: renewal ahead of expiry, at max(validity / 10, 5 s) left or less than the deadline, onto a new handle; a
//   failed renewal keeps the handle; no `expires_at`, no renewal; the clock is read at each use (R3).
// - R4: a new route, with a fresh request key, after the handle's end or a renewal refused with NOT_AUTHORISED.
// - R5: a replaced handle stays until its end, or past `kLeaseRetiredKept`, and never while a call is open on it.
// - R6: the hook moves a subscription to the new handle; inside it the lease hands out that handle, renewing nothing.
// - R7: `retry_is_safe`, and one retry, on another handle, only after NOT_AUTHORISED or NOT_READY.
// - R8: on a confined module's thread the renewal runs as a prepared call; no handle with less than the deadline
//   left; `route_async` answers on the module thread once one has it.
// - R9: a typed client on a lease follows it. The lease closes with its route set.
#include "check.hpp"

#include <logos/sdk/consumer.hpp>
#include <logos/sdk/gen/logos_common.hpp>
#include <logos/sdk/runtime.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using namespace logos::sdk;
using Detail = ::logos::invalid_params_detail;

constexpr std::uint64_t kT0 = 1'767'225'600'000u;  // 2026-01-01, Unix ms
constexpr std::uint64_t kValidity = 60'000u;
const std::uint8_t kEmptyMap[1] = {0xa0};
const std::vector<std::uint8_t> kSchema = {0xa0};

logos_result_t answer_ok() { return logos_result_t{LOGOS_OK, nullptr, nullptr, 0}; }
logos_result_t answer_code(logos_error_code_t c) { return logos_result_t{c, nullptr, nullptr, 0}; }

bool eventually(const std::function<bool()>& done) {
    for (int i = 0; i < 2500 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return done();
}

// --- One materialized handle ---------------------------------------------------------------------

struct MockCall {
    logos_async_complete_fn complete = nullptr;
    void* user_data = nullptr;
    std::string method;
    std::vector<std::uint8_t> params;
    std::atomic<bool> submitted{false};
    std::atomic<bool> released{false};
};

void call_submit(logos_async_call_t* c) { static_cast<MockCall*>(c->state)->submitted.store(true); }
void call_cancel(logos_async_call_t*) {}
void call_release(logos_async_call_t* c) { static_cast<MockCall*>(c->state)->released.store(true); }

const logos_async_call_vtable_t kCallVtable = {
    kAsyncCallAbiVersion, sizeof(logos_async_call_vtable_t), &call_submit, &call_cancel, &call_release,
};

struct MockHandle {
    std::string route_id;
    std::atomic<int> code{LOGOS_OK};  // what its calls answer
    std::atomic<int> calls{0};
    std::atomic<int> released{0};
    std::mutex mu;
    logos_route_end_handler_t end_cb = nullptr;
    void* end_ud = nullptr;
    logos_subscription_end_handler_t sub_end_cb = nullptr;
    void* sub_end_ud = nullptr;
    std::unordered_map<logos_subscription_id_t, std::pair<logos_event_handler_t, void*>> subs;
    logos_subscription_id_t next_sub = 1;
    std::deque<MockCall> prepared;

    // The handle's end, and its subscriptions' with it.
    void end(logos_error_code_t reason) {
        logos_route_end_handler_t cb = nullptr;
        void* ud = nullptr;
        logos_subscription_end_handler_t sub_cb = nullptr;
        void* sub_ud = nullptr;
        std::vector<logos_subscription_id_t> ended;
        {
            std::lock_guard<std::mutex> lock(mu);
            cb = end_cb;
            ud = end_ud;
            sub_cb = sub_end_cb;
            sub_ud = sub_end_ud;
            for (const auto& [id, h] : subs) ended.push_back(id);
            subs.clear();
        }
        if (cb != nullptr) cb(reason, ud);
        if (sub_cb != nullptr) {
            for (logos_subscription_id_t id : ended) sub_cb(id, reason, sub_ud);
        }
    }
    std::size_t subscriptions() {
        std::lock_guard<std::mutex> lock(mu);
        return subs.size();
    }
    // An event to each subscription, as the binding delivers one.
    void deliver(const std::vector<std::uint8_t>& bytes) {
        std::vector<std::pair<logos_event_handler_t, void*>> to;
        {
            std::lock_guard<std::mutex> lock(mu);
            for (const auto& [id, h] : subs) to.push_back(h);
        }
        for (const auto& [h, ud] : to) h("e", bytes.data(), bytes.size(), ud);
    }
};

std::atomic<int> g_subscribe_code{LOGOS_OK};  // what every handle's `subscribe` answers

MockHandle& handle_of(logos_route_handle_t* r) { return *static_cast<MockHandle*>(r->state); }

logos_result_t route_call(logos_route_handle_t* r, const char*, const std::uint8_t*, std::size_t, std::uint8_t** out,
                          std::size_t* n) {
    MockHandle& h = handle_of(r);
    h.calls.fetch_add(1);
    const int code = h.code.load();
    if (code != LOGOS_OK) return answer_code(static_cast<logos_error_code_t>(code));
    // A value of the typed client's response type (R9's test); the raw calls ignore it.
    static const std::vector<std::uint8_t> answer = encode_unchecked(Detail{});
    *n = answer.size();
    *out = new std::uint8_t[answer.size()];
    std::memcpy(*out, answer.data(), answer.size());
    return answer_ok();
}
void route_release_response(logos_route_handle_t*, std::uint8_t* p, std::size_t) { delete[] p; }
logos_result_t route_subscribe(logos_route_handle_t* r, const char*, logos_event_handler_t h, void* ud,
                               logos_subscription_id_t* out) {
    MockHandle& m = handle_of(r);
    if (g_subscribe_code.load() != LOGOS_OK) return answer_code(static_cast<logos_error_code_t>(g_subscribe_code.load()));
    std::lock_guard<std::mutex> lock(m.mu);
    *out = m.next_sub++;
    m.subs.emplace(*out, std::make_pair(h, ud));
    return answer_ok();
}
logos_result_t route_unsubscribe(logos_route_handle_t* r, logos_subscription_id_t id) {
    MockHandle& m = handle_of(r);
    std::lock_guard<std::mutex> lock(m.mu);
    m.subs.erase(id);
    return answer_ok();
}
void route_release(logos_route_handle_t* r) { handle_of(r).released.fetch_add(1); }
logos_result_t route_prepare(logos_route_handle_t* r, const char* m, const std::uint8_t*, std::size_t,
                             const logos_async_options_t*, const logos_async_callbacks_t* cbs, logos_async_call_t* out) {
    MockHandle& h = handle_of(r);
    const int code = h.code.load();
    if (code != LOGOS_OK) return answer_code(static_cast<logos_error_code_t>(code));
    std::lock_guard<std::mutex> lock(h.mu);
    MockCall& c = h.prepared.emplace_back();
    c.complete = cbs->complete;
    c.user_data = cbs->user_data;
    c.method = m;
    *out = logos_async_call_t{&kCallVtable, &c};
    return answer_ok();
}
logos_result_t route_observe_end(logos_route_handle_t* r, logos_route_end_handler_t cb, void* ud) {
    MockHandle& m = handle_of(r);
    std::lock_guard<std::mutex> lock(m.mu);
    m.end_cb = cb;
    m.end_ud = ud;
    return answer_ok();
}
logos_result_t route_observe_sub_end(logos_route_handle_t* r, logos_subscription_end_handler_t cb, void* ud) {
    MockHandle& m = handle_of(r);
    std::lock_guard<std::mutex> lock(m.mu);
    m.sub_end_cb = cb;
    m.sub_end_ud = ud;
    return answer_ok();
}

const logos_route_vtable_t kRouteVtable = {
    kRouteVtableAbiVersion, sizeof(logos_route_vtable_t), &route_call,    &route_release_response,
    &route_subscribe,       &route_unsubscribe,           &route_release, &route_prepare,
    &route_observe_end,     &route_observe_sub_end,
};

// --- The Runtime Control mock ----------------------------------------------------------------------

void write_record(cbor::Writer& w, const std::string& id, std::optional<std::uint64_t> expires_at,
                  bool include_invocation = false) {
    std::uint64_t n = 3u;
    if (expires_at.has_value()) ++n;
    if (include_invocation) ++n;
    w.map(n);  // deterministic order: shorter keys first ("route"(5), "state"(5), "module"(6), "expires_at"(10), "invocation"(10))
    w.text("route");
    w.text(id);
    w.text("state");
    w.text("ready");
    w.text("module");
    w.text("provider_module");
    if (expires_at.has_value()) {
        w.text("expires_at");
        w.uint(*expires_at);
    }
    if (include_invocation) {
        w.text("invocation");
        w.map(0);
    }
}

void write_renewal_session(cbor::Writer& w, const RenewalSession& sess) {
    switch (sess.outcome) {
        case RenewalSessionOutcome::Continued:
            // Deterministic order: "outcome"(7), "revision"(8), "expires_at"(10), "valid_for_ms"(12).
            w.map(4);
            w.text("outcome");
            w.text("continued");
            w.text("revision");
            w.uint(sess.revision);
            w.text("expires_at");
            w.uint(sess.expires_at);
            w.text("valid_for_ms");
            w.uint(sess.valid_for_ms);
            break;
        case RenewalSessionOutcome::NotContinued:
            w.map(1);
            w.text("outcome");
            w.text("not-continued");
            break;
        case RenewalSessionOutcome::Unconfirmed:
            w.map(1);
            w.text("outcome");
            w.text("unconfirmed");
            break;
    }
}

std::string text_field(std::span<const std::uint8_t> params, std::string_view key) {
    auto v = decode_payload(params);
    if (!v || !v->is(cbor::Kind::Map)) return {};
    const cbor::Value* f = v->find(key);
    return f != nullptr && f->is(cbor::Kind::Text) ? std::string(f->text_view()) : std::string();
}

struct MockRc {
    std::atomic<std::uint64_t>* clock = nullptr;  // the Runtime's
    std::uint64_t validity = kValidity;           // 0: routes without `expires_at`
    std::atomic<int> establish_code{LOGOS_OK};
    std::atomic<int> renew_code{LOGOS_OK};
    std::atomic<int> establishes{0};
    std::atomic<int> renews{0};
    std::atomic<int> closes{0};

    std::function<void(std::string_view)> before_blocking;  // runs before a blocking call is answered

    struct RenewConfig {
        bool active = false;
        bool include_invocation = false;
        std::optional<RenewalSession> session;
        std::optional<std::optional<std::uint64_t>> override_route_expires_at;
        std::uint64_t advance_clock_ms = 0;
    };
    RenewConfig renew_cfg;

    std::mutex mu;
    std::vector<std::string> keys;                 // of each establish_route
    std::map<std::string, std::uint64_t> expiry;   // route id -> expires_at
    std::map<std::string, bool> closed;            // closed at the Runtime
    std::map<std::string, bool> revoked;           // revoked at the Runtime
    std::deque<MockHandle> handles;                // every materialization, in order
    std::deque<MockCall> prepared;                 // the prepared Runtime Control calls
    int next_route = 1;
    logos_runtime_control_binding_t binding{vtable(), this};

    std::uint64_t now() const { return clock->load(); }

    // The answer to `method` now: a status and a response.
    std::pair<logos_error_code_t, std::vector<std::uint8_t>> answer(std::string_view method,
                                                                     std::span<const std::uint8_t> params) {
        std::vector<std::uint8_t> out;
        cbor::Writer w(out);
        std::lock_guard<std::mutex> lock(mu);
        if (method == "establish_route") {
            establishes.fetch_add(1);
            keys.push_back(text_field(params, "request_key"));
            if (establish_code.load() != LOGOS_OK) return {static_cast<logos_error_code_t>(establish_code.load()), {}};
            const std::string id = "route-" + std::to_string(next_route++);
            std::optional<std::uint64_t> exp;
            if (validity > 0) {
                exp = now() + validity;
                expiry[id] = *exp;
            }
            w.map(3);
            w.text("routes");
            w.array(1);
            write_record(w, id, exp);
            w.text("partial");
            w.boolean(false);
            w.text("continuations");
            w.array(0);
            return {LOGOS_OK, out};
        }
        if (method == "renew_route") {
            renews.fetch_add(1);
            const std::string id = text_field(params, "route");
            if (renew_code.load() != LOGOS_OK) return {static_cast<logos_error_code_t>(renew_code.load()), {}};
            // [SPEC RUNTIME l.3094, l.3343] A closed, revoked or expired route is not renewed, refused by cause
            // (l.1261-1262): closure is a readiness failure, revocation and expiry are authorization failures.
            const auto e = expiry.find(id);
            if (revoked[id] || (e != expiry.end() && now() >= e->second)) return {LOGOS_ERR_NOT_AUTHORISED, {}};
            if (closed[id]) return {LOGOS_ERR_NOT_READY, {}};
            if (renew_cfg.active && renew_cfg.advance_clock_ms > 0) {
                clock->fetch_add(renew_cfg.advance_clock_ms);
            }
            std::optional<std::uint64_t> exp;
            if (renew_cfg.active && renew_cfg.override_route_expires_at.has_value()) {
                exp = *renew_cfg.override_route_expires_at;
                if (exp.has_value()) expiry[id] = *exp;
            } else if (validity > 0) {
                exp = now() + validity;
                expiry[id] = *exp;
            }
            const bool has_sess = renew_cfg.active && renew_cfg.session.has_value();
            const bool has_inv = renew_cfg.active && renew_cfg.include_invocation;
            // Deterministic order: "route"(5), "session"(7).
            w.map(has_sess ? 2u : 1u);
            w.text("route");
            write_record(w, id, exp, has_inv);
            if (has_sess) {
                w.text("session");
                write_renewal_session(w, *renew_cfg.session);
            }
            return {LOGOS_OK, out};
        }
        if (method == "close_route") {
            closes.fetch_add(1);
            closed[text_field(params, "route")] = true;
            w.map(1);
            w.text("state");
            w.text("closed");
            return {LOGOS_OK, out};
        }
        return {LOGOS_ERR_METHOD_NOT_FOUND, {}};
    }

    // Completes the prepared Runtime Control call `i`, answered at the time it completes, on this thread.
    void complete(std::size_t i) {
        MockCall* c = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (i >= prepared.size()) {
                CHECK(i < prepared.size());
                return;
            }
            c = &prepared[i];
        }
        auto [code, bytes] = answer(c->method, c->params);
        c->complete(c->user_data, logos_result_t{code, nullptr, nullptr, 0}, bytes.empty() ? nullptr : bytes.data(),
                    bytes.size(), logos_response_owner_t{});
    }
    std::size_t prepared_count() {
        std::lock_guard<std::mutex> lock(mu);
        return prepared.size();
    }
    // A handle that was never made reads as a fresh one, so a check on it fails instead of the test crashing.
    MockHandle& handle(std::size_t i) {
        static MockHandle none;
        std::lock_guard<std::mutex> lock(mu);
        return i < handles.size() ? handles[i] : none;
    }
    std::size_t handle_count() {
        std::lock_guard<std::mutex> lock(mu);
        return handles.size();
    }
    std::string key(std::size_t i) {
        std::lock_guard<std::mutex> lock(mu);
        return i < keys.size() ? keys[i] : std::string("(none)");
    }
    // The route's end at the Runtime, before its handles hear of it.
    void revoke(const std::string& id) {
        std::lock_guard<std::mutex> lock(mu);
        revoked[id] = true;
    }
    void close(const std::string& id) {
        std::lock_guard<std::mutex> lock(mu);
        closed[id] = true;
    }

    static const logos_runtime_control_vtable_t* vtable() {
        static const logos_runtime_control_vtable_t v = {
            kRuntimeControlVtableAbiVersion,
            sizeof(logos_runtime_control_vtable_t),
            {},
            [](const logos_runtime_control_binding_t* b, const char* m, const std::uint8_t* p, std::size_t n,
               std::uint8_t** out, std::size_t* out_n) {
                auto* self = static_cast<MockRc*>(b->state);
                if (self->before_blocking) self->before_blocking(m);
                auto [code, bytes] = self->answer(m, {p, n});
                if (code != LOGOS_OK) return answer_code(code);
                *out_n = bytes.size();
                *out = new std::uint8_t[bytes.size()];
                std::memcpy(*out, bytes.data(), bytes.size());
                return answer_ok();
            },
            [](const logos_runtime_control_binding_t*, std::uint8_t* p, std::size_t) { delete[] p; },
            [](const logos_runtime_control_binding_t*, const char*, logos_event_handler_t, void*,
               logos_subscription_id_t*) { return answer_code(LOGOS_ERR_NOT_READY); },
            [](const logos_runtime_control_binding_t*, logos_subscription_id_t) { return answer_ok(); },
            [](const logos_runtime_control_binding_t* b, const char* route_id, const std::uint8_t[32],
               const std::uint8_t*, std::size_t, logos_route_handle_t* out) {
                auto* self = static_cast<MockRc*>(b->state);
                std::lock_guard<std::mutex> lock(self->mu);
                MockHandle& h = self->handles.emplace_back();
                h.route_id = route_id;
                *out = logos_route_handle_t{&kRouteVtable, &h};
                return answer_ok();
            },
            [](const logos_runtime_control_binding_t*, const std::uint8_t*, std::size_t, const std::uint8_t[32],
               logos_runtime_control_binding_t*, std::uint64_t*) { return answer_code(LOGOS_ERR_NOT_READY); },
            [](logos_runtime_control_binding_t*) {},
            [](const logos_runtime_control_binding_t* b, const char* m, const std::uint8_t* p, std::size_t n,
               const logos_async_options_t*, const logos_async_callbacks_t* cbs, logos_async_call_t* out) {
                auto* self = static_cast<MockRc*>(b->state);
                std::lock_guard<std::mutex> lock(self->mu);
                MockCall& c = self->prepared.emplace_back();
                c.complete = cbs->complete;
                c.user_data = cbs->user_data;
                c.method = m;
                c.params.assign(p, p + n);
                *out = logos_async_call_t{&kCallVtable, &c};
                return answer_ok();
            },
            [](const logos_runtime_control_binding_t*, logos_subscription_end_handler_t, void*) {
                return answer_ok();
            },
        };
        return &v;
    }
};

RouteRequest request(std::string key = {}) {
    RouteRequest r;
    r.request_key = std::move(key);
    r.schema_cbor = kSchema;
    return r;
}

// A route set over the mock, shared (not confined), and the clock that the Runtime and the lease share.
struct Fixture {
    std::atomic<std::uint64_t> now{kT0};
    LazyServiceThread svc;
    std::shared_ptr<ReleaseSet> set = std::make_shared<ReleaseSet>();
    MockRc rc;
    RouteSet routes;
    std::vector<LeaseReplacement> replaced;  // what the hook saw
    std::mutex replaced_mu;

    explicit Fixture(std::uint64_t validity = kValidity) {
        rc.clock = &now;
        rc.validity = validity;
        routes = RouteSet::from_raw(&rc.binding, set, &svc, &svc);
    }
    ~Fixture() {
        routes.close();
        set->sweep_all();
        svc.close();
        set->sweep_all();
    }
    LeaseOptions options(LeaseReplacedCallback hook = {}) {
        LeaseOptions o;
        o.clock = [this] { return now.load(); };
        if (hook) {
            o.on_replaced = std::move(hook);
        } else {
            o.on_replaced = [this](const LeaseReplacement& r) {
                std::lock_guard<std::mutex> lock(replaced_mu);
                replaced.push_back(r);
            };
        }
        return o;
    }
    RouteLease lease(std::string key = {}) {
        auto l = routes.lease(request(std::move(key)), options());
        CHECK(l.has_value());
        return l ? *l : RouteLease{};
    }
    std::size_t replacements() {
        std::lock_guard<std::mutex> lock(replaced_mu);
        return replaced.size();
    }
};

// --- R7 -------------------------------------------------------------------------------------------

TEST(lease_retry_is_safe_only_before_admission) {
    for (ErrorCode c : {ErrorCode::Ok, ErrorCode::MethodNotFound, ErrorCode::InvalidParams, ErrorCode::Module,
                        ErrorCode::Transport, ErrorCode::Timeout, ErrorCode::VersionMismatch, ErrorCode::Cancelled}) {
        CHECK(!retry_is_safe(c));
    }
    CHECK(retry_is_safe(ErrorCode::NotAuthorised));
    CHECK(retry_is_safe(ErrorCode::NotReady));
    static_assert(retry_is_safe(ErrorCode::NotReady), "a constant expression");
}

// --- R1: what a lease is made of --------------------------------------------------------------------

TEST(lease_is_one_route_with_a_schema) {
    Fixture f;
    RouteRequest all = request();
    all.cardinality = RouteCardinality::AllRuntimeVisible;
    auto a = f.routes.lease(all, f.options());
    CHECK(!a.has_value() && a.error().code == ErrorCode::InvalidParams);
    RouteRequest empty = request();
    empty.schema_cbor.clear();
    auto e = f.routes.lease(empty, f.options());
    CHECK(!e.has_value() && e.error().code == ErrorCode::InvalidParams);
    auto none = RouteSet{}.lease(request());
    CHECK(!none.has_value() && none.error().code == ErrorCode::NotReady);
    CHECK_EQ(f.rc.establishes.load(), 0);  // no Runtime Control call until a use
    auto l = f.routes.lease(request());
    CHECK(l.has_value());
    CHECK_EQ(f.rc.establishes.load(), 0);
    CHECK(!l->expires_at().has_value());
    CHECK(l->runtime_route_id().empty());
}

TEST(lease_opens_at_its_first_use_with_the_request_key) {
    Fixture f;
    RouteLease lease = f.lease("caller-key");
    auto r = lease.route();
    CHECK(r.has_value());
    CHECK_EQ(f.rc.establishes.load(), 1);
    CHECK_EQ(f.rc.key(0), std::string("caller-key"));
    CHECK_EQ(lease.runtime_route_id(), std::string("route-1"));
    CHECK(lease.expires_at() == std::optional<std::uint64_t>(kT0 + kValidity));
    CHECK_EQ(f.replacements(), 0u);  // the first open replaces nothing
}

// --- R2, R3 -----------------------------------------------------------------------------------------

TEST(lease_renews_ahead_of_expiry_onto_a_new_handle) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    // A tenth of the validity left: not yet.
    f.now = kT0 + kValidity - kValidity / 10;
    auto same = lease.route();
    CHECK(same.has_value() && same->route_id() == h1->route_id());
    CHECK_EQ(f.rc.renews.load(), 0);
    // Less: due. The clock is read at this use: nothing renews from a timer.
    f.now = kT0 + kValidity - kValidity / 10 + 1;
    const std::uint64_t due = f.now.load();
    auto h2 = lease.route();
    CHECK(h2.has_value() && h2->route_id() != h1->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 1);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-1"));
    CHECK(lease.expires_at() == std::optional<std::uint64_t>(due + kValidity));
    CHECK_EQ(f.replacements(), 1u);
    CHECK(f.replacements() == 1u && f.replaced[0].old_route.route_id() == h1->route_id());
    CHECK(f.replacements() == 1u && f.replaced[0].new_route.route_id() == h2->route_id());
    CHECK(f.replacements() == 1u && !f.replaced[0].reopened);
    // [SPEC RUNTIME l.3338] The old handle stays: its session ends at its own expiry.
    CHECK_EQ(f.rc.handle(0).released.load(), 0);
    CHECK(h1->call_raw("m", kEmptyMap).has_value());
    // A deadline longer than what is left renews first.
    f.now = due + 1000;
    const std::uint64_t left = kValidity - 1000;
    auto fits = lease.route(left);
    CHECK(fits.has_value() && fits->route_id() == h2->route_id());
    auto h3 = lease.route(left + 1);
    CHECK(h3.has_value() && h3->route_id() != h2->route_id());
    CHECK_EQ(f.rc.renews.load(), 2);
}

// [ROUTE-LEASE R2; Fable F5] In the blocking form the use that ran a renewal, and each use that waited for it, gets the
// new handle whatever it has left: no better handle exists. Here a deadline longer than the validity.
TEST(lease_hands_the_renewed_handle_to_the_uses_that_waited) {
    Fixture f;
    RouteLease lease = f.lease();
    CHECK(lease.route().has_value());
    f.now = kT0 + kValidity - 1000;
    std::atomic<bool> in_renewal{false};
    std::atomic<bool> go{false};
    f.rc.before_blocking = [&](std::string_view m) {
        if (m != "renew_route") return;
        in_renewal = true;
        (void)eventually([&] { return go.load(); });
    };
    std::optional<Result<Route>> ran, waited;
    std::thread a([&] { ran = lease.route(kValidity * 2); });
    CHECK(eventually([&] { return in_renewal.load(); }));
    std::thread b([&] { waited = lease.route(kValidity * 2); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // b waits for a's renewal
    go = true;
    a.join();
    b.join();
    CHECK(ran.has_value() && ran->has_value());
    CHECK(waited.has_value() && waited->has_value() && ran.has_value() && ran->has_value() &&
          (*waited)->route_id() == (*ran)->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
}

TEST(lease_renewal_floor_is_five_seconds) {
    Fixture f(20'000);  // a tenth is 2 s: the 5 s floor decides
    RouteLease lease = f.lease();
    CHECK(lease.route().has_value());
    f.now = kT0 + 20'000 - 5'000;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 0);
    f.now = kT0 + 20'000 - 4'999;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 1);
}

TEST(lease_without_expires_at_never_renews) {
    Fixture f(0);
    RouteLease lease = f.lease();
    CHECK(lease.route().has_value());
    CHECK(!lease.expires_at().has_value());
    f.now = kT0 + 365ull * 24 * 3600 * 1000;
    CHECK(lease.route(1'000'000).has_value());
    CHECK(lease.renew_if_due().has_value());
    CHECK_EQ(f.rc.renews.load(), 0);
    CHECK_EQ(f.rc.establishes.load(), 1);
}

TEST(lease_failed_renewal_keeps_the_handle) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    f.rc.renew_code = LOGOS_ERR_NOT_READY;
    f.now = kT0 + kValidity - 1000;
    auto kept = lease.route();
    CHECK(kept.has_value() && kept->route_id() == h1->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
    auto r = lease.renew_if_due();
    CHECK(!r.has_value() && r.error().code == ErrorCode::NotReady);
    // Not with less than the deadline left.
    auto late = lease.route(1001);
    CHECK(!late.has_value() && late.error().code == ErrorCode::NotReady);
    f.rc.renew_code = LOGOS_OK;
    CHECK(lease.renew_if_due().has_value());
    CHECK(lease.route().has_value() && lease.route()->route_id() != h1->route_id());
}

// --- R4 -------------------------------------------------------------------------------------------

TEST(lease_reopens_after_the_handle_ended) {
    Fixture f;
    RouteLease lease = f.lease("caller-key");
    auto h1 = lease.route();
    CHECK(h1.has_value());
    f.rc.revoke("route-1");
    f.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);  // the route's end, reported
    auto h2 = lease.route();
    CHECK(h2.has_value() && h2->route_id() != h1->route_id());
    // The handle's end alone does not say the route ended: one renewal, refused, then the open.
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 2);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-2"));
    // [SPEC RUNTIME l.3074-3082] Not the first key: that one would replay the ended route.
    CHECK(f.rc.key(1) != f.rc.key(0));
    CHECK(f.rc.key(1).rfind("sdk-req-", 0) == 0);
    CHECK_EQ(f.replacements(), 1u);
    CHECK(f.replacements() == 1u && f.replaced[0].reopened);
    // Once a renewal said the route ended, a use opens without one; with a fresh key too.
    f.rc.revoke("route-2");
    f.rc.handle(1).end(LOGOS_ERR_NOT_AUTHORISED);
    f.rc.establish_code = LOGOS_ERR_NOT_AUTHORISED;
    auto refused = lease.route();
    CHECK(!refused.has_value() && refused.error().code == ErrorCode::NotAuthorised);
    CHECK_EQ(f.rc.renews.load(), 2);
    f.rc.establish_code = LOGOS_OK;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 2);
    CHECK_EQ(f.rc.establishes.load(), 4);
    CHECK(f.rc.key(3) != f.rc.key(0));
}

// [SPEC INTERFACE l.1443, l.1456; RUNTIME l.3335, l.3338] A handle that ended with TRANSPORT_ERROR lost its invocation
// path, not its route: the renewal makes a replacement handle for the same route.
TEST(lease_renews_after_a_handle_ended_with_transport_error) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    f.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
    auto h2 = lease.route();
    CHECK(h2.has_value() && h2->route_id() != h1->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 1);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-1"));
    CHECK(lease.expires_at() == std::optional<std::uint64_t>(kT0 + kValidity));
    CHECK_EQ(f.replacements(), 1u);
    CHECK(f.replacements() == 1u && !f.replaced[0].reopened);
    // A refusal that does not say the route ended keeps the lease on it: the next use renews again.
    f.rc.handle(1).end(LOGOS_ERR_TRANSPORT);
    f.rc.renew_code = LOGOS_ERR_TRANSPORT;
    auto refused = lease.route();
    CHECK(!refused.has_value() && refused.error().code == ErrorCode::Transport);
    CHECK_EQ(f.rc.establishes.load(), 1);
    f.rc.renew_code = LOGOS_OK;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.renews.load(), 3);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-1"));
}

// [SPEC RUNTIME l.3094, l.1261-1262] A route closed outside the lease: its handle ends with NOT_READY, and so is its
// renewal refused. That NOT_READY after the handle's end says the route ended: the lease opens a new one. (Before the
// end, a NOT_READY renewal keeps the handle: `lease_failed_renewal_keeps_the_handle`.)
TEST(lease_reopens_when_a_renewal_after_the_end_is_not_ready) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    f.rc.close("route-1");
    f.rc.handle(0).end(LOGOS_ERR_NOT_READY);
    auto h2 = lease.route();
    CHECK(h2.has_value() && h2->route_id() != h1->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 2);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-2"));
    CHECK(f.replacements() == 1u && f.replaced[0].reopened);
}

TEST(lease_reopens_when_a_late_renewal_is_refused) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    // Past the end, which was not reported: the renewal is refused with NOT_AUTHORISED (RUNTIME l.3094).
    f.now = kT0 + kValidity + 1;
    auto h2 = lease.route();
    CHECK(h2.has_value() && h2->route_id() != h1->route_id());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK_EQ(f.rc.establishes.load(), 2);
    CHECK_EQ(lease.runtime_route_id(), std::string("route-2"));
    CHECK(lease.expires_at() == std::optional<std::uint64_t>(kT0 + kValidity + 1 + kValidity));
    CHECK(f.replaced.size() == 1u && f.replaced[0].reopened);
    // A refused open is the use's failure; the next use tries again.
    f.rc.revoke("route-2");
    f.rc.handle(1).end(LOGOS_ERR_NOT_AUTHORISED);
    f.rc.establish_code = LOGOS_ERR_NOT_AUTHORISED;
    auto refused = lease.route();
    CHECK(!refused.has_value() && refused.error().code == ErrorCode::NotAuthorised);
    f.rc.establish_code = LOGOS_OK;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.establishes.load(), 4);
}

// --- R5 -------------------------------------------------------------------------------------------

TEST(lease_keeps_a_replaced_handle_until_its_end) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h1 = lease.route();
    CHECK(h1.has_value());
    // A prepared call open on the first handle.
    auto call = h1->prepare_raw("m", kEmptyMap, std::nullopt, [](Result<std::vector<std::uint8_t>>) {});
    CHECK(call.has_value());
    f.now = kT0 + kValidity - 1000;
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.handle_count(), 2u);
    f.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);  // its session's end
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.handle(0).released.load(), 0);  // the call is open
    call->release();
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.handle(0).released.load(), 1);
    // Past `kLeaseRetiredKept` replaced handles that have not ended, the oldest goes.
    for (std::size_t i = 0; i < kLeaseRetiredKept + 2; ++i) {
        f.now = f.now.load() + kValidity - 1000;
        CHECK(lease.route().has_value());
    }
    CHECK_EQ(f.rc.handle(1).released.load(), 1);
    CHECK_EQ(f.rc.handle(2).released.load(), 1);
    CHECK_EQ(f.rc.handle(3).released.load(), 0);
}

// --- R6 -------------------------------------------------------------------------------------------

TEST(lease_hook_moves_a_subscription_to_the_new_handle) {
    Fixture f;
    std::shared_ptr<RouteLease> self = std::make_shared<RouteLease>();
    std::shared_ptr<Subscription> sub = std::make_shared<Subscription>();
    std::vector<std::uint64_t> olds;
    std::thread::id hook_thread;
    int renews_in_hook = -1;
    bool new_handle_in_hook = false;
    auto l = f.routes.lease(request(), f.options([&](const LeaseReplacement& r) {
        hook_thread = std::this_thread::get_id();
        olds.push_back(r.old_route.route_id());
        // Subscribe on the new handle, then end the old subscription.
        auto next = r.new_route.subscribe_raw("e", [](std::vector<std::uint8_t>) {});
        CHECK(next.has_value());
        (void)sub->unsubscribe();
        *sub = std::move(*next);
        // Inside the hook the lease hands out the new handle and renews nothing, though the deadline is past the
        // route's end. (Once: a hook that renewed would replace the handle again, and run again, for ever.)
        if (olds.size() == 1) {
            const int before = f.rc.renews.load();
            auto in = self->route(kValidity * 10);
            new_handle_in_hook = in.has_value() && in->route_id() == r.new_route.route_id();
            renews_in_hook = f.rc.renews.load() - before;
        }
    }));
    CHECK(l.has_value());
    *self = *l;
    auto h1 = l->route();
    CHECK(h1.has_value());
    auto first = h1->subscribe_raw("e", [](std::vector<std::uint8_t>) {});
    CHECK(first.has_value());
    *sub = std::move(*first);
    CHECK_EQ(f.rc.handle(0).subscriptions(), 1u);
    // A listener's renewal: `renew_if_due`.
    f.now = kT0 + kValidity - 1000;
    CHECK(l->renew_if_due().has_value());
    CHECK_EQ(f.rc.renews.load(), 1);
    CHECK(hook_thread == std::this_thread::get_id());
    CHECK_EQ(f.rc.handle(0).subscriptions(), 0u);
    CHECK_EQ(f.rc.handle(1).subscriptions(), 1u);
    CHECK(new_handle_in_hook);
    CHECK_EQ(renews_in_hook, 0);
    // One hook per replacement, in their order.
    f.now = f.now.load() + kValidity - 1000;
    CHECK(l->renew_if_due().has_value());
    CHECK_EQ(olds.size(), 2u);
    CHECK(olds.size() == 2u && olds[0] == h1->route_id());
    CHECK_EQ(f.rc.handle(2).subscriptions(), 1u);
    (void)sub->unsubscribe();
    self.reset();
}

// [ROUTE-LEASE R6; Fable F7] The hook never runs under the lease's lock: while it runs, another thread's use of the
// lease returns. (Under the lock that use would wait until the hook ended; the hook waits for it only a while.)
TEST(lease_hook_runs_outside_the_lease_lock) {
    Fixture f;
    std::shared_ptr<RouteLease> self = std::make_shared<RouteLease>();
    std::optional<std::thread> other;
    std::atomic<bool> other_done{false};
    std::atomic<int> returned_in_hook{-1};
    auto l = f.routes.lease(request(), f.options([&](const LeaseReplacement&) {
        other.emplace([&] {
            (void)self->route();
            other_done = true;
        });
        returned_in_hook = eventually([&] { return other_done.load(); }) ? 1 : 0;
    }));
    CHECK(l.has_value());
    *self = *l;
    CHECK(l->route().has_value());
    f.now = kT0 + kValidity - 1000;
    CHECK(l->route().has_value());  // renews: the hook runs
    if (other) other->join();
    CHECK_EQ(returned_in_hook.load(), 1);
    self.reset();
}

// [ROUTE-LEASE R6; Fable F6] A subscription made through a lease client is the lease's to carry: at each replacement,
// before the hook, it is made on the new handle, then its part on the old one ends. The consumer holds one object.
TEST(lease_carries_a_subscription_made_through_it) {
    Fixture f;
    std::size_t on_new_in_hook = 99;
    auto l = f.routes.lease(request(), f.options([&](const LeaseReplacement&) {
        on_new_in_hook = f.rc.handle(f.rc.handle_count() - 1).subscriptions();
    }));
    CHECK(l.has_value());
    ClientRoute client(*l);
    std::atomic<int> ends{0};
    auto sub = client.subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode) { ends.fetch_add(1); });
    CHECK(sub.has_value());
    CHECK_EQ(f.rc.handle(0).subscriptions(), 1u);
    f.now = kT0 + kValidity - 1000;
    CHECK(l->renew_if_due().has_value());
    CHECK_EQ(on_new_in_hook, 1u);  // the hook found it on the new handle
    CHECK_EQ(f.rc.handle(0).subscriptions(), 0u);
    CHECK_EQ(f.rc.handle(1).subscriptions(), 1u);
    CHECK(sub.has_value() && static_cast<bool>(*sub));
    // A handle's end is not the subscription's; a re-open carries it too.
    f.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);
    f.rc.revoke("route-1");
    f.rc.handle(1).end(LOGOS_ERR_NOT_AUTHORISED);
    CHECK(l->route().has_value());
    CHECK_EQ(l->runtime_route_id(), std::string("route-2"));
    CHECK_EQ(f.rc.handle(2).subscriptions(), 1u);
    // A refusal a later handle may not repeat: the old part stays, and the next replacement tries again.
    g_subscribe_code = LOGOS_ERR_NOT_READY;
    f.now = f.now.load() + kValidity - 1000;
    CHECK(l->renew_if_due().has_value());
    g_subscribe_code = LOGOS_OK;
    CHECK_EQ(f.rc.handle(2).subscriptions(), 1u);
    CHECK_EQ(f.rc.handle(3).subscriptions(), 0u);
    f.now = f.now.load() + kValidity - 1000;
    CHECK(l->renew_if_due().has_value());
    CHECK_EQ(f.rc.handle(2).subscriptions(), 0u);
    CHECK_EQ(f.rc.handle(4).subscriptions(), 1u);
    CHECK_EQ(ends.load(), 0);
    // The consumer's unsubscribe ends it for good.
    CHECK(sub.has_value() && sub->unsubscribe().has_value());
    CHECK_EQ(f.rc.handle(4).subscriptions(), 0u);
    f.now = f.now.load() + kValidity - 1000;
    CHECK(l->renew_if_due().has_value());
    CHECK_EQ(f.rc.handle(5).subscriptions(), 0u);
    CHECK_EQ(ends.load(), 0);
}

// Its own ends: a resubscription refused with a contract error, and the SDK's (an event that does not decode). Each
// reaches `on_end` once and is carried no more. A closed lease ends it without `on_end`.
TEST(lease_carried_subscription_ends_only_by_its_own_end) {
    {
        Fixture f;
        RouteLease lease = f.lease();
        ClientRoute client(lease);
        std::atomic<int> ends{0};
        std::atomic<int> code{0};
        auto sub = client.subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode c) {
            code = static_cast<int>(c);
            ends.fetch_add(1);
        });
        CHECK(sub.has_value());
        g_subscribe_code = LOGOS_ERR_INVALID_PARAMS;
        f.now = kT0 + kValidity - 1000;
        CHECK(lease.renew_if_due().has_value());
        g_subscribe_code = LOGOS_OK;
        CHECK_EQ(ends.load(), 1);
        CHECK_EQ(code.load(), static_cast<int>(ErrorCode::InvalidParams));
        CHECK_EQ(f.rc.handle(0).subscriptions(), 0u);
        f.now = f.now.load() + kValidity - 1000;
        CHECK(lease.renew_if_due().has_value());
        CHECK_EQ(f.rc.handle(2).subscriptions(), 0u);
        CHECK_EQ(ends.load(), 1);
    }
    {
        Fixture f;
        RouteLease lease = f.lease();
        ClientRoute client(lease);
        std::atomic<int> ends{0};
        std::atomic<int> code{0};
        auto sub = client.subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode c) {
            code = static_cast<int>(c);
            ends.fetch_add(1);
        });
        CHECK(sub.has_value());
        f.rc.handle(0).deliver({0x01});  // not a `Detail`
        CHECK(eventually([&] { return ends.load() == 1; }));
        CHECK_EQ(code.load(), static_cast<int>(ErrorCode::Module));
        f.now = kT0 + kValidity - 1000;
        CHECK(lease.renew_if_due().has_value());
        CHECK_EQ(f.rc.handle(1).subscriptions(), 0u);
        CHECK_EQ(ends.load(), 1);
        // A closed lease ends a carried subscription, without `on_end`.
        auto other = client.subscribe<Detail>("e", [](const Detail&) {}, [&](ErrorCode) { ends.fetch_add(1); });
        CHECK(other.has_value());
        CHECK_EQ(f.rc.handle(1).subscriptions(), 1u);
        lease.close();
        CHECK_EQ(f.rc.handle(1).subscriptions(), 0u);
        CHECK_EQ(ends.load(), 1);
    }
}

// --- R7 -------------------------------------------------------------------------------------------

TEST(lease_retries_once_on_another_handle_only_when_safe) {
    struct Case {
        logos_error_code_t code;
        int attempts;
    };
    for (const Case c : {Case{LOGOS_ERR_NOT_AUTHORISED, 2}, Case{LOGOS_ERR_NOT_READY, 2}, Case{LOGOS_ERR_TRANSPORT, 1},
                         Case{LOGOS_ERR_TIMEOUT, 1}, Case{LOGOS_ERR_MODULE, 1}, Case{LOGOS_ERR_CANCELLED, 1}}) {
        Fixture f;
        RouteLease lease = f.lease();
        auto h1 = lease.route();
        CHECK(h1.has_value());
        f.rc.handle(0).code = c.code;
        int attempts = 0;
        std::vector<std::uint64_t> on;
        auto r = lease.call([&](const Route& route) {
            ++attempts;
            on.push_back(route.route_id());
            return route.call_raw("m", kEmptyMap);
        });
        CHECK_EQ(attempts, c.attempts);
        if (c.attempts == 2) {
            CHECK(r.has_value());
            CHECK(on.size() == 2u && on[0] != on[1]);  // never on the handle that refused
            CHECK_EQ(f.rc.renews.load(), 1);           // the route was live: renewed
        } else {
            CHECK(!r.has_value() && r.error().code == from_c(c.code));
            CHECK_EQ(f.rc.renews.load(), 0);
        }
    }
}

TEST(lease_retries_no_more_than_once) {
    Fixture f;
    RouteLease lease = f.lease();
    CHECK(lease.route().has_value());
    f.rc.handle(0).code = LOGOS_ERR_NOT_AUTHORISED;
    int attempts = 0;
    auto r = lease.call([&](const Route& route) {
        ++attempts;
        if (f.rc.handle_count() > 1) f.rc.handle(1).code = LOGOS_ERR_NOT_AUTHORISED;
        return route.call_raw("m", kEmptyMap);
    });
    CHECK_EQ(attempts, 2);
    CHECK(!r.has_value() && r.error().code == ErrorCode::NotAuthorised);
    // No other handle to be had: the first failure stands.
    Fixture g;
    RouteLease other = g.lease();
    CHECK(other.route().has_value());
    g.rc.handle(0).code = LOGOS_ERR_NOT_READY;
    g.rc.renew_code = LOGOS_ERR_NOT_READY;
    attempts = 0;
    auto s = other.call([&](const Route& route) {
        ++attempts;
        return route.call_raw("m", kEmptyMap);
    });
    CHECK_EQ(attempts, 1);
    CHECK(!s.has_value() && s.error().code == ErrorCode::NotReady);
}

// --- R8: a confined module's thread -------------------------------------------------------------------

struct Confined {
    std::atomic<std::uint64_t> now{kT0};
    MockRc rc;
    std::shared_ptr<detail::InstanceCore> core;
    std::unique_ptr<RouteSet> routes;

    Confined() {
        rc.clock = &now;
        logos_module_init_input_t in{};
        in.runtime_control = &rc.binding;
        core = std::make_shared<detail::InstanceCore>(in, true);
        CHECK(core->start_confined());
        routes = std::make_unique<RouteSet>(RouteSet::create(Services(core.get())));
    }
    ~Confined() {
        routes.reset();
        core->release_set->sweep_all();
        if (core->module_thread) core->module_thread->close();
        core->service_thread.close();
        core->release_set->sweep_all();
    }
    template <class F>
    void on_module_thread(F&& f) {
        CHECK(core->module_thread->call_sync(std::forward<F>(f)));
    }
    bool is_module_thread() const { return core->module_thread->runs_on_this_thread(); }
};

TEST(lease_on_a_confined_thread_renews_in_the_background) {
    Confined c;
    std::atomic<int> hooks{0};
    std::atomic<int> hooks_off_thread{0};
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    o.on_replaced = [&](const LeaseReplacement&) {
        hooks.fetch_add(1);
        if (!c.is_module_thread()) hooks_off_thread.fetch_add(1);
    };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    // The first open, from a thread that may block.
    auto h1 = lease->route();
    CHECK(h1.has_value());
    c.now = kT0 + kValidity - 2000;  // due, with 2 s left
    std::optional<Result<Route>> plain, tight;
    std::atomic<int> answered{0};
    Result<Route> waited = unexpected(Failure(ErrorCode::Module));
    std::atomic<bool> answered_on_thread{false};
    c.on_module_thread([&] {
        plain = lease->route(1000);   // fits: the current handle, the renewal started
        tight = lease->route(3000);   // does not: NOT_READY, nothing dispatched
        lease->route_async(3000, [&](Result<Route> r) {
            waited = std::move(r);
            answered_on_thread = c.is_module_thread();
            answered.fetch_add(1);
        });
    });
    CHECK(plain.has_value() && plain->has_value() && (*plain)->route_id() == h1->route_id());
    CHECK(tight.has_value() && !tight->has_value() && tight->error().code == ErrorCode::NotReady);
    CHECK_EQ(answered.load(), 0);
    CHECK_EQ(c.rc.prepared_count(), 1u);  // one renewal for all three
    CHECK_EQ(c.rc.renews.load(), 0);
    std::thread([&] { c.rc.complete(0); }).join();  // the answer, on a thread of the Runtime's
    CHECK(eventually([&] { return answered.load() == 1; }));
    CHECK(waited.has_value() && waited->route_id() != h1->route_id());
    CHECK(answered_on_thread.load());
    CHECK_EQ(hooks.load(), 1);
    CHECK_EQ(hooks_off_thread.load(), 0);
    CHECK_EQ(c.rc.renews.load(), 1);
    // A route that ended: the open runs in the background too; a renewal refused with NOT_AUTHORISED opens one.
    c.now = kT0 + 3 * kValidity;
    std::optional<Result<Route>> during;
    c.on_module_thread([&] { during = lease->route(); });
    CHECK(during.has_value() && !during->has_value() && during->error().code == ErrorCode::NotReady);
    CHECK_EQ(c.rc.prepared_count(), 2u);
    std::thread([&] { c.rc.complete(1); }).join();  // renew_route: NOT_AUTHORISED
    CHECK(eventually([&] { return c.rc.prepared_count() == 3u; }));
    std::thread([&] { c.rc.complete(2); }).join();  // establish_route
    CHECK(eventually([&] { return hooks.load() == 2; }));
    CHECK_EQ(c.rc.establishes.load(), 2);
    std::optional<Result<Route>> after;
    c.on_module_thread([&] { after = lease->route(); });
    CHECK(after.has_value() && after->has_value());
    CHECK_EQ(lease->runtime_route_id(), std::string("route-2"));
    c.on_module_thread([&] { lease->close(); });  // on the module thread: no blocking close_route
    CHECK_EQ(c.rc.closes.load(), 0);
}

// [ROUTE-LEASE R4, R8] The same in the background: after a TRANSPORT_ERROR end a renewal, which keeps the route; after a
// NOT_READY end a renewal refused with NOT_READY, then the open.
TEST(lease_on_a_confined_thread_renews_after_a_handle_end) {
    Confined c;
    std::atomic<int> hooks{0};
    std::atomic<int> reopens{0};
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    o.on_replaced = [&](const LeaseReplacement& r) {
        hooks.fetch_add(1);
        if (r.reopened) reopens.fetch_add(1);
    };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    CHECK(lease->route().has_value());  // the first open, from a thread that may block
    c.rc.handle(0).end(LOGOS_ERR_TRANSPORT);
    std::optional<Result<Route>> during;
    c.on_module_thread([&] { during = lease->route(); });
    CHECK(during.has_value() && !during->has_value() && during->error().code == ErrorCode::NotReady);
    CHECK_EQ(c.rc.prepared_count(), 1u);
    std::thread([&] { c.rc.complete(0); }).join();  // renew_route: OK
    CHECK(eventually([&] { return hooks.load() == 1; }));
    CHECK_EQ(reopens.load(), 0);
    CHECK_EQ(c.rc.establishes.load(), 1);
    CHECK_EQ(lease->runtime_route_id(), std::string("route-1"));
    // Closed outside the lease.
    c.rc.close("route-1");
    c.rc.handle(1).end(LOGOS_ERR_NOT_READY);
    c.on_module_thread([&] { during = lease->route(); });
    CHECK(during.has_value() && !during->has_value() && during->error().code == ErrorCode::NotReady);
    CHECK_EQ(c.rc.prepared_count(), 2u);
    std::thread([&] { c.rc.complete(1); }).join();  // renew_route: NOT_READY
    CHECK(eventually([&] { return c.rc.prepared_count() == 3u; }));
    std::thread([&] { c.rc.complete(2); }).join();  // establish_route
    CHECK(eventually([&] { return hooks.load() == 2; }));
    CHECK_EQ(reopens.load(), 1);
    CHECK_EQ(c.rc.renews.load(), 2);
    CHECK_EQ(lease->runtime_route_id(), std::string("route-2"));
    c.on_module_thread([&] { lease->close(); });
}

// [ROUTE-LEASE R8] One lease used from its module's thread and from another: a callback that waits for a renewal that
// blocks on the other thread is answered when it ends, on the module's thread.
TEST(lease_answers_a_waiting_callback_after_a_blocking_renewal) {
    Confined c;
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    CHECK(lease->route().has_value());  // the first open, from a thread that may block
    c.now = kT0 + kValidity - 2000;     // due, with 2 s left
    std::atomic<bool> in_renewal{false};
    std::atomic<bool> go{false};
    c.rc.before_blocking = [&](std::string_view m) {
        if (m != "renew_route") return;
        in_renewal = true;
        (void)eventually([&] { return go.load(); });
    };
    std::optional<Result<Route>> renewed;
    std::thread other([&] { renewed = lease->route(); });
    CHECK(eventually([&] { return in_renewal.load(); }));
    std::atomic<int> answered{0};
    std::atomic<bool> on_thread{false};
    Result<Route> got = unexpected(Failure(ErrorCode::Module));
    c.on_module_thread([&] {
        lease->route_async(3000, [&](Result<Route> r) {
            got = std::move(r);
            on_thread = c.is_module_thread();
            answered.fetch_add(1);
        });
    });
    CHECK_EQ(answered.load(), 0);         // the current handle does not have 3 s left: it waits
    CHECK_EQ(c.rc.prepared_count(), 0u);  // for the running renewal, not a second one
    go = true;
    other.join();
    CHECK(renewed.has_value() && renewed->has_value());
    CHECK(eventually([&] { return answered.load() == 1; }));
    CHECK(got.has_value() && renewed.has_value() && renewed->has_value() &&
          got->route_id() == (*renewed)->route_id());
    CHECK(on_thread.load());
    CHECK_EQ(c.rc.renews.load(), 1);
    c.on_module_thread([&] { lease->close(); });
}

// A thread that waits for a lease's background renewal returns when the route set closes: the close releases the
// renewal's prepared call, whose completion then never comes.
TEST(lease_wait_ends_when_its_route_set_closes) {
    Confined c;
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    CHECK(lease->route().has_value());
    c.now = kT0 + kValidity - 2000;
    std::optional<Result<Route>> started;
    c.on_module_thread([&] { started = lease->route(3000); });  // the renewal, in the background
    CHECK(started.has_value() && !started->has_value());
    CHECK_EQ(c.rc.prepared_count(), 1u);  // never completed
    std::atomic<bool> done{false};
    std::optional<Result<Route>> waited;
    std::thread other([&] {
        waited = lease->route();  // due: waits for the running renewal
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!done.load());
    c.routes->close();
    const bool returned = eventually([&] { return done.load(); });
    CHECK(returned);
    if (!returned) lease->close();  // the way out where the close did not reach the lease
    other.join();
    CHECK(waited.has_value() && !waited->has_value() && waited->error().code == ErrorCode::NotReady);
}

#if LOGOS_SDK_EXCEPTIONS
// [Fable F3] Something that throws between a renewal's start and its end (here the caller's clock, read as the renewal
// ends) leaves no use waiting for it: the next use runs a renewal of its own.
TEST(lease_renewal_that_throws_leaves_no_use_waiting) {
    Fixture f;
    std::atomic<bool> armed{false};
    LeaseOptions o = f.options();
    o.clock = [&]() -> std::uint64_t {
        if (armed.load() && f.rc.renews.load() == 1) {
            armed = false;
            throw std::runtime_error("the clock failed");
        }
        return f.now.load();
    };
    auto l = f.routes.lease(request(), o);
    CHECK(l.has_value());
    CHECK(l->route().has_value());
    f.now = kT0 + kValidity - 1000;  // due
    armed = true;
    bool threw = false;
    try {
        (void)l->route();
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
    CHECK_EQ(f.rc.renews.load(), 1);
    std::atomic<bool> done{false};
    std::optional<Result<Route>> next;
    std::thread other([&] {
        next = l->route();
        done = true;
    });
    const bool returned = eventually([&] { return done.load(); });
    CHECK(returned);
    if (!returned) l->close();  // the way out where the renewal stayed marked as running
    other.join();
    CHECK(next.has_value() && next->has_value());
    CHECK_EQ(f.rc.renews.load(), 2);
}

// The same with a callback waiting on the module's thread: it is answered with a failure there.
TEST(lease_renewal_that_throws_answers_the_waiting_callbacks) {
    Confined c;
    std::atomic<bool> armed{false};
    LeaseOptions o;
    o.clock = [&]() -> std::uint64_t {
        if (armed.load() && c.rc.renews.load() == 1) {
            armed = false;
            throw std::runtime_error("the clock failed");
        }
        return c.now.load();
    };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    CHECK(lease->route().has_value());
    c.now = kT0 + kValidity - 2000;
    std::atomic<bool> in_renewal{false};
    std::atomic<bool> go{false};
    c.rc.before_blocking = [&](std::string_view m) {
        if (m != "renew_route") return;
        in_renewal = true;
        (void)eventually([&] { return go.load(); });
    };
    armed = true;
    std::atomic<bool> threw{false};
    std::thread other([&] {
        try {
            (void)lease->route();
        } catch (const std::runtime_error&) {
            threw = true;
        }
    });
    CHECK(eventually([&] { return in_renewal.load(); }));
    std::atomic<int> answered{0};
    std::atomic<bool> on_thread{false};
    Result<Route> got = Route{};
    c.on_module_thread([&] {
        lease->route_async(3000, [&](Result<Route> r) {
            got = std::move(r);
            on_thread = c.is_module_thread();
            answered.fetch_add(1);
        });
    });
    go = true;
    other.join();
    CHECK(threw.load());
    const bool heard = eventually([&] { return answered.load() == 1; });
    CHECK(heard);
    if (!heard) {  // the renewal stayed marked as running: the next use would wait for ever
        c.on_module_thread([&] { lease->close(); });
        return;
    }
    CHECK(!got.has_value() && got.error().code == ErrorCode::Module);
    CHECK(on_thread.load());
    // And the next use renews.
    c.rc.before_blocking = {};
    CHECK(lease->route().has_value());
    CHECK_EQ(c.rc.renews.load(), 2);
    c.on_module_thread([&] { lease->close(); });
}
#endif

// --- R9, and the lease's end ---------------------------------------------------------------------------

TEST(lease_typed_client_follows_the_lease) {
    Fixture f;
    RouteLease lease = f.lease();
    ClientRoute client(lease);
    CHECK(static_cast<bool>(client));
    CHECK(!client.route());
    CHECK((client.call_typed<Detail, Detail>("m", Detail{}).has_value()));
    CHECK_EQ(f.rc.establishes.load(), 1);
    // Past the route's end the client's next call re-opens.
    f.rc.revoke("route-1");
    f.rc.handle(0).end(LOGOS_ERR_NOT_AUTHORISED);
    CHECK((client.call_typed<Detail, Detail>("m", Detail{}).has_value()));
    CHECK_EQ(f.rc.establishes.load(), 2);
    CHECK_EQ(f.rc.renews.load(), 1);
    // A refused preparation is retried on another handle, which gets the callback.
    f.rc.handle(1).code = LOGOS_ERR_NOT_AUTHORISED;
    int done = 0;
    auto prep = client.prepare_typed<Detail, Detail>("m", Detail{}, std::nullopt, [&](Result<Detail>) { ++done; });
    CHECK(prep.has_value());
    CHECK_EQ(f.rc.renews.load(), 2);
    CHECK_EQ(f.rc.handle(2).prepared.size(), 1u);
    prep->release();
}

TEST(lease_closes_with_its_route_set) {
    Fixture f;
    RouteLease lease = f.lease();
    RouteLease other = f.lease();
    // `close` releases the handles and closes the route at the Runtime; nothing opens again.
    CHECK(other.route().has_value());
    CHECK_EQ(f.rc.handle_count(), 1u);
    other.close();
    CHECK_EQ(f.rc.closes.load(), 1);
    CHECK_EQ(f.rc.handle(0).released.load(), 1);
    auto after = other.route();
    CHECK(!after.has_value() && after.error().code == ErrorCode::NotReady);
    CHECK(!other.renew_if_due().has_value());
    CHECK_EQ(f.rc.establishes.load(), 1);
    // The route set's close closes its leases.
    CHECK(lease.route().has_value());
    CHECK_EQ(f.rc.establishes.load(), 2);
    f.routes.close();
    CHECK_EQ(f.rc.handle(1).released.load(), 1);
    auto r = lease.route();
    CHECK(!r.has_value() && r.error().code == ErrorCode::NotReady);
    CHECK_EQ(f.rc.establishes.load(), 2);
}

TEST(lease_non_blocking_thread_guard_qt_main_thread) {
    // [S1-C5] On a plain non-SDK thread (simulating Qt's main thread in `logos-qt-host` SharedHooks
    // mode) guarded by `NonBlockingThreadGuard`, blocking calls are refused with `NOT_READY`, and
    // `RouteLease::{route_async, renew_if_due, close}` stay strictly non-blocking.
    Fixture f;
    RouteLease lease = f.lease();
    std::atomic<bool> blocking_called{false};
    f.rc.before_blocking = [&](std::string_view) { blocking_called.store(true); };

    CHECK(!logos::sdk::is_on_module_thread());
    CHECK(!logos::sdk::is_non_blocking_thread());
    {
        logos::sdk::NonBlockingThreadGuard qt_main;
        CHECK(!logos::sdk::is_on_module_thread());
        CHECK(logos::sdk::is_non_blocking_thread());

        // Blocking RC & route open calls fail immediately without reaching the mock.
        const std::uint8_t kEmpty[1] = {0xa0};
        auto rc_res = f.routes.call_rc_raw("list_modules", kEmpty);
        CHECK(!rc_res.has_value() && rc_res.error().code == ErrorCode::NotReady);
        auto open_res = f.routes.open_route(request());
        CHECK(!open_res.has_value() && open_res.error().code == ErrorCode::NotReady);
        CHECK(!blocking_called.load());

        // `RouteLease::route_async` starts a prepared async establish rather than blocking.
        std::atomic<bool> got_route{false};
        Route materialized;
        lease.route_async(std::nullopt, [&](Result<Route> r) {
            if (r) {
                materialized = *r;
                got_route.store(true);
            }
        });
        CHECK(!blocking_called.load());
        CHECK_EQ(f.rc.prepared_count(), 1u);
        std::thread([&] { f.rc.complete(0); }).join();
        CHECK(eventually([&] { return got_route.load(); }));
        CHECK(!blocking_called.load());

        // Blocking `Route::call_raw` on the materialized handle is also refused on this thread.
        auto call_res = materialized.call_raw("m", kEmpty);
        CHECK(!call_res.has_value() && call_res.error().code == ErrorCode::NotReady);

        // `renew_if_due` and `close` also stay strictly non-blocking under `NonBlockingThreadGuard`.
        f.now.store(kT0 + kValidity - 1000);
        CHECK(lease.renew_if_due().has_value());
        CHECK(!blocking_called.load());
        CHECK_EQ(f.rc.prepared_count(), 2u);
        lease.close();
        CHECK(!blocking_called.load());
        CHECK_EQ(f.rc.closes.load(), 0);  // no blocking close_route on non-blocking thread
    }
    CHECK(!logos::sdk::is_non_blocking_thread());
}

// --- RUNTIME §9.3.16: renew_route_response.session outcome & effective expiry bounds -------------

TEST(lease_renewal_session_continued_caps_expiry_and_tracks_revision) {
    // 1. `session.expires_at` earlier than `route.expires_at` caps lease expiry.
    {
        Fixture f;
        RouteLease lease = f.lease();
        CHECK(lease.route().has_value());
        CHECK(lease.expires_at() == kT0 + kValidity);

        const std::uint64_t t_renew = kT0 + kValidity - 1000u;
        f.now = t_renew;
        f.rc.renew_cfg = MockRc::RenewConfig{
            .active = true,
            .include_invocation = false,
            .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/1u,
                                      /*expires_at=*/t_renew + 20'000u, /*valid_for_ms=*/50'000u},
            .override_route_expires_at = std::optional<std::uint64_t>(t_renew + 60'000u),
            .advance_clock_ms = 0u,
        };
        CHECK(lease.renew_if_due().has_value());
        CHECK(lease.expires_at() == t_renew + 20'000u);

        // 2. `attempt_start_ms + session.valid_for_ms` earlier than both `session.expires_at` and `route.expires_at`
        //    caps lease expiry, even when the clock advances during `renew_route`.
        const std::uint64_t t_renew2 = t_renew + 19'000u;
        f.now = t_renew2;
        f.rc.renew_cfg = MockRc::RenewConfig{
            .active = true,
            .include_invocation = false,
            .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/2u,
                                      /*expires_at=*/t_renew2 + 40'000u, /*valid_for_ms=*/15'000u},
            .override_route_expires_at = std::optional<std::uint64_t>(t_renew2 + 60'000u),
            .advance_clock_ms = 2'000u,  // attempt_start is t_renew2, finish is t_renew2 + 2s
        };
        CHECK(lease.renew_if_due().has_value());
        CHECK(lease.expires_at() == t_renew2 + 15'000u);

        // 3. Non-advancing `session.revision` (equal or lower) is rejected without advancing `expires_at`.
        const std::uint64_t t_renew3 = t_renew2 + 14'000u;
        f.now = t_renew3;
        f.rc.renew_cfg = MockRc::RenewConfig{
            .active = true,
            .include_invocation = false,
            .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/2u,
                                      /*expires_at=*/t_renew3 + 30'000u, /*valid_for_ms=*/30'000u},
            .override_route_expires_at = std::optional<std::uint64_t>(t_renew3 + 60'000u),
            .advance_clock_ms = 0u,
        };
        auto stale_res = lease.renew_if_due();
        CHECK(!stale_res && stale_res.error().code == ErrorCode::Transport);
        CHECK(lease.expires_at() == t_renew2 + 15'000u);  // predecessor bound preserved!

        // 4. `valid_for_ms == 0` is rejected without advancing `expires_at`.
        f.rc.renew_cfg.session->revision = 3u;
        f.rc.renew_cfg.session->valid_for_ms = 0u;
        auto zero_res = lease.renew_if_due();
        CHECK(!zero_res && zero_res.error().code == ErrorCode::Transport);
        CHECK(lease.expires_at() == t_renew2 + 15'000u);

        // 5. Already-elapsed bound (`bound <= now()`) is rejected without advancing `expires_at`.
        f.rc.renew_cfg.session->valid_for_ms = 30'000u;
        f.rc.renew_cfg.session->expires_at = t_renew3;  // == now()
        auto elapsed_res = lease.renew_if_due();
        CHECK(!elapsed_res && elapsed_res.error().code == ErrorCode::Transport);
        CHECK(lease.expires_at() == t_renew2 + 15'000u);

        // 6. Saturating addition on huge `valid_for_ms` does not overflow and uses `min(session.expires_at, route.expires_at)`.
        f.rc.renew_cfg.session->revision = 3u;
        f.rc.renew_cfg.session->expires_at = t_renew3 + 25'000u;
        f.rc.renew_cfg.session->valid_for_ms = (std::numeric_limits<std::uint64_t>::max)();
        CHECK(lease.renew_if_due().has_value());
        CHECK(lease.expires_at() == t_renew3 + 25'000u);
    }

    // 7. When `route.expires_at` is absent on `renew_route`, `continued` still installs finite session expiry.
    {
        Fixture f;
        RouteLease lease = f.lease();
        CHECK(lease.route().has_value());
        const std::uint64_t t_renew = kT0 + kValidity - 1000u;
        f.now = t_renew;
        f.rc.renew_cfg = MockRc::RenewConfig{
            .active = true,
            .include_invocation = false,
            .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/1u,
                                      /*expires_at=*/t_renew + 12'000u, /*valid_for_ms=*/20'000u},
            .override_route_expires_at = std::optional<std::uint64_t>(std::nullopt),
            .advance_clock_ms = 0u,
        };
        CHECK(lease.renew_if_due().has_value());
        CHECK(lease.expires_at() == t_renew + 12'000u);
    }
}

TEST(lease_renewal_session_not_continued_and_unconfirmed) {
    Fixture f;
    RouteLease lease = f.lease();
    auto h0 = lease.route();
    CHECK(h0.has_value());
    const std::uint64_t initial_exp = kT0 + kValidity;
    CHECK(lease.expires_at() == initial_exp);

    // First establish session revision = 5 via `continued`.
    const std::uint64_t t1 = kT0 + kValidity - 2000u;
    f.now = t1;
    f.rc.renew_cfg = MockRc::RenewConfig{
        .active = true,
        .include_invocation = false,
        .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/5u,
                                  /*expires_at=*/t1 + 30'000u, /*valid_for_ms=*/30'000u},
        .override_route_expires_at = std::optional<std::uint64_t>(t1 + 60'000u),
        .advance_clock_ms = 0u,
    };
    auto h1 = lease.route();
    CHECK(h1.has_value());
    const std::uint64_t pred_exp = t1 + 30'000u;
    CHECK(lease.expires_at() == pred_exp);
    const std::size_t handles_after_h1 = f.rc.handle_count();

    // 1. `unconfirmed`: MUST NOT materialize or advance `expires_at`; keeps live `current` under predecessor bound.
    const std::uint64_t t2 = pred_exp - 2000u;
    f.now = t2;
    f.rc.renew_cfg = MockRc::RenewConfig{
        .active = true,
        .include_invocation = false,
        .session = RenewalSession{RenewalSessionOutcome::Unconfirmed, 0u, 0u, 0u},
        .override_route_expires_at = std::optional<std::uint64_t>(t2 + 60'000u),
        .advance_clock_ms = 0u,
    };
    auto r_unc = lease.renew_if_due();
    CHECK(!r_unc && r_unc.error().code == ErrorCode::Transport);
    CHECK(lease.expires_at() == pred_exp);
    CHECK_EQ(f.rc.handle_count(), handles_after_h1);  // did NOT materialize!
    auto live_handle = lease.route(1000u);  // 2s left fits 1s deadline: returns live predecessor handle
    CHECK(live_handle.has_value() && live_handle->route_id() == h1->route_id());

    // 2. `not-continued` WITHOUT `invocation`: MUST NOT materialize or advance `expires_at`.
    f.rc.renew_cfg.session = RenewalSession{RenewalSessionOutcome::NotContinued, 0u, 0u, 0u};
    f.rc.renew_cfg.include_invocation = false;
    auto r_nc_no_inv = lease.renew_if_due();
    CHECK(!r_nc_no_inv && r_nc_no_inv.error().code == ErrorCode::Transport);
    CHECK(lease.expires_at() == pred_exp);
    CHECK_EQ(f.rc.handle_count(), handles_after_h1);

    // 3. `not-continued` WITH `invocation`: materializes replacement handle, advances to `route.expires_at`,
    //    AND resets `session_revision` so a later `continued` starting at revision 1 succeeds.
    f.rc.renew_cfg.include_invocation = true;
    CHECK(lease.renew_if_due().has_value());
    CHECK(lease.expires_at() == t2 + 60'000u);
    CHECK_EQ(f.rc.handle_count(), handles_after_h1 + 1u);

    const std::uint64_t t3 = t2 + 59'000u;
    f.now = t3;
    f.rc.renew_cfg = MockRc::RenewConfig{
        .active = true,
        .include_invocation = false,
        .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/1u,
                                  /*expires_at=*/t3 + 25'000u, /*valid_for_ms=*/25'000u},
        .override_route_expires_at = std::optional<std::uint64_t>(t3 + 60'000u),
        .advance_clock_ms = 0u,
    };
    CHECK(lease.renew_if_due().has_value());
    CHECK(lease.expires_at() == t3 + 25'000u);
}

TEST(lease_confined_renewal_session_bounds_and_unconfirmed) {
    Confined c;
    LeaseOptions o;
    o.clock = [&] { return c.now.load(); };
    auto lease = c.routes->lease(request(), o);
    CHECK(lease.has_value());
    CHECK(lease->route().has_value());  // initial open off module thread

    const std::uint64_t t_start = kT0 + kValidity - 2000u;
    c.now = t_start;
    c.rc.renew_cfg = MockRc::RenewConfig{
        .active = true,
        .include_invocation = false,
        .session = RenewalSession{RenewalSessionOutcome::Continued, /*revision=*/1u,
                                  /*expires_at=*/t_start + 50'000u, /*valid_for_ms=*/18'000u},
        .override_route_expires_at = std::optional<std::uint64_t>(t_start + 60'000u),
        .advance_clock_ms = 1'000u,
    };
    std::atomic<int> answered{0};
    Result<Route> got = unexpected(Failure(ErrorCode::Module));
    c.on_module_thread([&] {
        lease->route_async(3000u, [&](Result<Route> r) {
            got = std::move(r);
            answered.fetch_add(1);
        });
    });
    CHECK_EQ(c.rc.prepared_count(), 1u);
    std::thread([&] { c.rc.complete(0); }).join();
    CHECK(eventually([&] { return answered.load() == 1; }));
    CHECK(got.has_value());
    CHECK(lease->expires_at() == t_start + 18'000u);

    // Async `unconfirmed` must NOT advance `expires_at` and answers waiting deadline callback with Transport.
    const std::uint64_t t2 = t_start + 17'000u;
    c.now = t2;
    c.rc.renew_cfg = MockRc::RenewConfig{
        .active = true,
        .include_invocation = false,
        .session = RenewalSession{RenewalSessionOutcome::Unconfirmed, 0u, 0u, 0u},
        .override_route_expires_at = std::optional<std::uint64_t>(t2 + 60'000u),
        .advance_clock_ms = 0u,
    };
    Result<Route> got2 = unexpected(Failure(ErrorCode::Module));
    c.on_module_thread([&] {
        lease->route_async(3000u, [&](Result<Route> r) {
            got2 = std::move(r);
            answered.fetch_add(1);
        });
    });
    CHECK_EQ(c.rc.prepared_count(), 2u);
    std::thread([&] { c.rc.complete(1); }).join();
    CHECK(eventually([&] { return answered.load() == 2; }));
    CHECK(!got2 && got2.error().code == ErrorCode::Transport);
    CHECK(lease->expires_at() == t_start + 18'000u);  // predecessor bound preserved!
    c.on_module_thread([&] { lease->close(); });
}

}  // namespace
