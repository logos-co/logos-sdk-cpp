// tests/lease_mock.hpp: what the route lease's tests share: a Runtime Control mock on a clock that the test moves, its
// route handles, and a route set over it, shared (`Fixture`) or a confined instance's (`Confined`).
//
// A route ends at its `expires_at`, after which a renewal is refused with NOT_AUTHORISED (RUNTIME l.3104). Each
// `materialize_route` makes a handle of its own. A prepared Runtime Control call is answered when the test completes it.
#ifndef LOGOS_TESTS_LEASE_MOCK_HPP
#define LOGOS_TESTS_LEASE_MOCK_HPP

#include "check.hpp"

#include <logos/sdk/consumer.hpp>
#include <logos/sdk/gen/logos_common.hpp>
#include <logos/sdk/runtime.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

// Hidden, as the SDK's types that it holds are (gcc 13 refuses a more visible holder).
namespace lease_mock LOGOS_SDK_HIDDEN {

using namespace logos::sdk;
using Detail = ::logos::invalid_params_detail;

inline constexpr std::uint64_t kT0 = 1'767'225'600'000u;  // 2026-01-01, Unix ms
inline constexpr std::uint64_t kValidity = 60'000u;
inline const std::uint8_t kEmptyMap[1] = {0xa0};
inline const std::vector<std::uint8_t> kSchema = {0xa0};

inline logos_result_t answer_ok() { return logos_result_t{LOGOS_OK, nullptr, nullptr, 0}; }
inline logos_result_t answer_code(logos_error_code_t c) { return logos_result_t{c, nullptr, nullptr, 0}; }

inline bool eventually(const std::function<bool()>& done) {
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
    std::atomic<bool> completed{false};
    bool always_answered = false;  // `MockRc::answers`
    // A call on a handle.
    bool on_route = false;
    std::atomic<bool> cancelled{false};
    std::mutex mu;
    std::condition_variable returned;
    bool running = false;  // its completion

    // Completes a call on a handle, on this thread, as the binding does: once, and never after its release. Whether it
    // did.
    bool answer(logos_error_code_t code, const std::vector<std::uint8_t>& bytes = {}) {
        {
            const std::lock_guard<std::mutex> lock(mu);
            if (!submitted.load() || released.load() || completed.exchange(true)) return false;
            running = true;
        }
        complete(user_data, logos_result_t{code, nullptr, nullptr, 0}, bytes.empty() ? nullptr : bytes.data(),
                 bytes.size(), logos_response_owner_t{});
        const std::lock_guard<std::mutex> lock(mu);
        running = false;
        returned.notify_all();
        return true;
    }
};

inline void call_submit(logos_async_call_t* c) { static_cast<MockCall*>(c->state)->submitted.store(true); }
inline void call_cancel(logos_async_call_t* c) { static_cast<MockCall*>(c->state)->cancelled.store(true); }
inline void before_answer(std::string_view what);
inline void call_release(logos_async_call_t* c) {
    auto& m = *static_cast<MockCall*>(c->state);
    if (m.on_route) {
        before_answer("release");
        // It waits for a completion that runs [SPEC INTERFACE l.2039], and none begins after it.
        std::unique_lock<std::mutex> lock(m.mu);
        m.returned.wait(lock, [&] { return !m.running; });
        m.released.store(true);
        return;
    }
    // As the Runtime's own, which returns once the completion has run.
    while (m.always_answered && m.submitted.load() && !m.completed.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    m.released.store(true);
}

inline const logos_async_call_vtable_t kCallVtable = {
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
    int running = 0;  // handlers and end callbacks, which the release waits for [SPEC INTERFACE l.1436]
    std::condition_variable returned;

    struct Running {
        MockHandle& h;
        explicit Running(MockHandle& handle) : h(handle) {  // under `mu`
            ++h.running;
        }
        Running(const Running&) = delete;
        Running& operator=(const Running&) = delete;
        ~Running() {
            std::lock_guard<std::mutex> lock(h.mu);
            --h.running;
            h.returned.notify_all();
        }
    };

    // The handle's end: its own only [SPEC INTERFACE l.1477]. Its subscriptions hear nothing more.
    void end(logos_error_code_t reason) {
        logos_route_end_handler_t cb = nullptr;
        void* ud = nullptr;
        std::optional<Running> run;
        {
            std::lock_guard<std::mutex> lock(mu);
            run.emplace(*this);
            cb = end_cb;
            ud = end_ud;
            subs.clear();
        }
        if (cb != nullptr) cb(reason, ud);
    }
    // Each subscription's own end, on this handle.
    void end_subscriptions(logos_error_code_t reason) {
        logos_subscription_end_handler_t cb = nullptr;
        void* ud = nullptr;
        std::vector<logos_subscription_id_t> ended;
        std::optional<Running> run;
        {
            std::lock_guard<std::mutex> lock(mu);
            run.emplace(*this);
            cb = sub_end_cb;
            ud = sub_end_ud;
            for (const auto& [id, h] : subs) ended.push_back(id);
            subs.clear();
        }
        if (cb == nullptr) return;
        for (logos_subscription_id_t id : ended) cb(id, reason, ud);
    }
    std::size_t subscriptions() {
        std::lock_guard<std::mutex> lock(mu);
        return subs.size();
    }
    // The prepared call `i`, or none.
    MockCall* prepared_call(std::size_t i) {
        std::lock_guard<std::mutex> lock(mu);
        return i < prepared.size() ? &prepared[i] : nullptr;
    }
    // An event to each subscription, as the binding delivers one.
    void deliver(const std::vector<std::uint8_t>& bytes) {
        std::vector<std::pair<logos_event_handler_t, void*>> to;
        std::optional<Running> run;
        {
            std::lock_guard<std::mutex> lock(mu);
            run.emplace(*this);
            for (const auto& [id, h] : subs) to.push_back(h);
        }
        for (const auto& [h, ud] : to) h("e", bytes.data(), bytes.size(), ud);
    }
};

inline std::atomic<int> g_subscribe_code{LOGOS_OK};  // what every handle's `subscribe` answers
inline std::atomic<int> g_subscribes{0};             // how often one was asked
inline std::atomic<std::thread::id> g_subscribed_on{};  // the thread of the last one
inline std::atomic<void (*)()> g_on_unsubscribe{nullptr};  // runs in the next `unsubscribe`, which is then refused
// Runs before a handle answers a "call", a "subscribe", an "unsubscribe" or the "release" of a prepared call: it can
// hold the answer.
inline std::atomic<const std::function<void(std::string_view)>*> g_before_answer{nullptr};
inline void before_answer(std::string_view what) {
    if (const auto* const f = g_before_answer.load()) (*f)(what);
}

#ifndef LOGOS_SDK_TEST_PAUSES
#error "the unit suites are compiled with -DLOGOS_SDK_TEST_PAUSES (tests/unit-flags.sh)"
#endif
// Runs `at` on the first thread that comes to the SDK's pause `where`, while this lives. One at a time.
class Pause {
public:
    Pause(std::string_view where, std::function<void()> at) : one_(std::make_shared<One>()) {
        one_->where = where;
        one_->at = std::move(at);
        set(one_);
        logos::sdk::detail::test_pause.store([](std::string_view here) noexcept {
            const std::shared_ptr<One> p = set(std::nullopt);
            if (p && here == p->where && !p->reached.exchange(true)) p->at();
        });
    }
    ~Pause() {
        logos::sdk::detail::test_pause.store(nullptr);
        set(nullptr);
    }
    Pause(const Pause&) = delete;
    Pause& operator=(const Pause&) = delete;
    bool reached() const { return one_->reached.load(); }

private:
    struct One {
        std::string_view where;
        std::function<void()> at;
        std::atomic<bool> reached{false};
    };
    // The one that lives, after `to` has replaced it, if given. A thread of another test may ask meanwhile.
    static std::shared_ptr<One> set(std::optional<std::shared_ptr<One>> to) {
        static std::mutex mu;
        static std::shared_ptr<One> now;
        std::lock_guard<std::mutex> lock(mu);
        if (to.has_value()) now = std::move(*to);
        return now;
    }
    const std::shared_ptr<One> one_;
};

inline MockHandle& handle_of(logos_route_handle_t* r) { return *static_cast<MockHandle*>(r->state); }

inline logos_result_t route_call(logos_route_handle_t* r, const char*, const std::uint8_t*, std::size_t, std::uint8_t** out,
                          std::size_t* n) {
    MockHandle& h = handle_of(r);
    h.calls.fetch_add(1);
    before_answer("call");
    const int code = h.code.load();
    if (code != LOGOS_OK) return answer_code(static_cast<logos_error_code_t>(code));
    // A value of the typed client's response type (R9's test); the raw calls ignore it.
    static const std::vector<std::uint8_t> answer = encode_unchecked(Detail{});
    *n = answer.size();
    *out = new std::uint8_t[answer.size()];
    std::memcpy(*out, answer.data(), answer.size());
    return answer_ok();
}
inline void route_release_response(logos_route_handle_t*, std::uint8_t* p, std::size_t) { delete[] p; }
inline logos_result_t route_subscribe(logos_route_handle_t* r, const char*, logos_event_handler_t h, void* ud,
                               logos_subscription_id_t* out) {
    MockHandle& m = handle_of(r);
    g_subscribed_on = std::this_thread::get_id();
    g_subscribes.fetch_add(1);
    before_answer("subscribe");
    if (g_subscribe_code.load() != LOGOS_OK) return answer_code(static_cast<logos_error_code_t>(g_subscribe_code.load()));
    std::lock_guard<std::mutex> lock(m.mu);
    *out = m.next_sub++;
    m.subs.emplace(*out, std::make_pair(h, ud));
    return answer_ok();
}
inline logos_result_t route_unsubscribe(logos_route_handle_t* r, logos_subscription_id_t id) {
    MockHandle& m = handle_of(r);
    if (void (*const at)() = g_on_unsubscribe.exchange(nullptr)) {
        at();
        return answer_code(LOGOS_ERR_TRANSPORT);
    }
    before_answer("unsubscribe");
    std::lock_guard<std::mutex> lock(m.mu);
    m.subs.erase(id);
    return answer_ok();
}
inline void route_release(logos_route_handle_t* r) {
    MockHandle& m = handle_of(r);
    {
        std::unique_lock<std::mutex> lock(m.mu);
        m.returned.wait(lock, [&] { return m.running == 0; });
    }
    m.released.fetch_add(1);
}
inline logos_result_t route_prepare(logos_route_handle_t* r, const char* m, const std::uint8_t*, std::size_t,
                             const logos_async_options_t*, const logos_async_callbacks_t* cbs, logos_async_call_t* out) {
    MockHandle& h = handle_of(r);
    const int code = h.code.load();
    if (code != LOGOS_OK) return answer_code(static_cast<logos_error_code_t>(code));
    std::lock_guard<std::mutex> lock(h.mu);
    MockCall& c = h.prepared.emplace_back();
    c.complete = cbs->complete;
    c.user_data = cbs->user_data;
    c.method = m;
    c.on_route = true;
    *out = logos_async_call_t{&kCallVtable, &c};
    return answer_ok();
}
inline logos_result_t route_observe_end(logos_route_handle_t* r, logos_route_end_handler_t cb, void* ud) {
    MockHandle& m = handle_of(r);
    std::lock_guard<std::mutex> lock(m.mu);
    m.end_cb = cb;
    m.end_ud = ud;
    return answer_ok();
}
inline logos_result_t route_observe_sub_end(logos_route_handle_t* r, logos_subscription_end_handler_t cb, void* ud) {
    MockHandle& m = handle_of(r);
    std::lock_guard<std::mutex> lock(m.mu);
    m.sub_end_cb = cb;
    m.sub_end_ud = ud;
    return answer_ok();
}

inline const logos_route_vtable_t kRouteVtable = {
    kRouteVtableAbiVersion, sizeof(logos_route_vtable_t), &route_call,    &route_release_response,
    &route_subscribe,       &route_unsubscribe,           &route_release, &route_prepare,
    &route_observe_end,     &route_observe_sub_end,
};

// --- The Runtime Control mock ----------------------------------------------------------------------

inline void write_record(cbor::Writer& w, const std::string& id, std::optional<std::uint64_t> expires_at,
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

inline void write_renewal_session(cbor::Writer& w, const RenewalSession& sess) {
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

inline std::string text_field(std::span<const std::uint8_t> params, std::string_view key) {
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
    std::function<void()> before_materialize;               // before a handle is made
    std::function<void()> before_release;                   // and before the binding is released
    std::atomic<int> materialize_code{LOGOS_OK};
    std::atomic<int> materializing{0};

    MockRc* remote = nullptr;  // whose binding `connect_remote` gives
    std::atomic<int> connects{0};
    std::atomic<int> binding_releases{0};

    struct RenewConfig {
        bool active = false;
        bool include_invocation = false;
        std::optional<RenewalSession> session;
        std::optional<std::optional<std::uint64_t>> override_route_expires_at;
        std::uint64_t advance_clock_ms = 0;
    };
    RenewConfig renew_cfg;

    // The next renewals answer `not-continued` with a descriptor, from which the lease makes one new handle although
    // the old one lives (R2); without one, plain ones again.
    void replace_handles(bool on) {
        std::lock_guard<std::mutex> lock(mu);
        renew_cfg = RenewConfig{};
        if (!on) return;
        renew_cfg.active = true;
        renew_cfg.include_invocation = true;
        renew_cfg.session = RenewalSession{RenewalSessionOutcome::NotContinued, 0, 0, 0};
    }

    std::mutex mu;
    std::vector<std::string> keys;                 // of each establish_route
    std::vector<std::vector<std::uint8_t>> asked;  // its whole request
    struct Materialized {
        std::array<std::uint8_t, 32> root{};
        std::vector<std::uint8_t> schema;
    };
    std::vector<Materialized> materialized;        // what each handle was made with
    std::map<std::string, std::uint64_t> expiry;   // route id -> expires_at
    std::map<std::string, bool> closed;            // closed at the Runtime
    std::map<std::string, bool> revoked;           // revoked at the Runtime
    std::deque<MockHandle> handles;                // every materialization, in order
    std::deque<MockCall> prepared;                 // the prepared Runtime Control calls
    bool answers = false;                          // a thread of the test answers them all: `answer_submitted`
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
            asked.emplace_back(params.begin(), params.end());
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
            // [SPEC RUNTIME l.3104, l.3353] A closed, revoked or expired route is not renewed, refused by cause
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
        c->completed.store(true);
    }
    // With `answers`, set before the first call: completes each prepared one that was submitted and has no answer yet.
    void answer_submitted() {
        for (std::size_t i = 0; i < prepared_count(); ++i) {
            const bool waits = [&] {
                std::lock_guard<std::mutex> lock(mu);
                return prepared[i].submitted.load() && !prepared[i].completed.load();
            }();
            if (waits) complete(i);
        }
    }
    // The method of the prepared call `i`, and how many there were of `method`.
    std::string prepared_method(std::size_t i) {
        std::lock_guard<std::mutex> lock(mu);
        return i < prepared.size() ? prepared[i].method : std::string("(none)");
    }
    std::size_t prepared_of(std::string_view method) {
        std::lock_guard<std::mutex> lock(mu);
        return static_cast<std::size_t>(
            std::count_if(prepared.begin(), prepared.end(), [&](const MockCall& c) { return c.method == method; }));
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
            [](const logos_runtime_control_binding_t* b, const char* route_id, const std::uint8_t root[32],
               const std::uint8_t* schema, std::size_t schema_n, logos_route_handle_t* out) {
                auto* self = static_cast<MockRc*>(b->state);
                self->materializing.fetch_add(1);
                if (self->before_materialize) self->before_materialize();
                self->materializing.fetch_sub(1);
                const int code = self->materialize_code.load();
                if (code != LOGOS_OK) return answer_code(static_cast<logos_error_code_t>(code));
                std::lock_guard<std::mutex> lock(self->mu);
                MockHandle& h = self->handles.emplace_back();
                h.route_id = route_id;
                Materialized& m = self->materialized.emplace_back();
                std::copy_n(root, m.root.size(), m.root.begin());
                if (schema_n > 0) m.schema.assign(schema, schema + schema_n);
                *out = logos_route_handle_t{&kRouteVtable, &h};
                return answer_ok();
            },
            [](const logos_runtime_control_binding_t* b, const std::uint8_t*, std::size_t, const std::uint8_t[32],
               logos_runtime_control_binding_t* out) {
                auto* self = static_cast<MockRc*>(b->state);
                self->connects.fetch_add(1);
                if (self->remote == nullptr) return answer_code(LOGOS_ERR_NOT_READY);
                *out = self->remote->binding;
                return answer_ok();
            },
            [](logos_runtime_control_binding_t* b) {
                auto* self = static_cast<MockRc*>(b->state);
                if (self->before_release) self->before_release();
                self->binding_releases.fetch_add(1);
            },
            [](const logos_runtime_control_binding_t* b, const char* m, const std::uint8_t* p, std::size_t n,
               const logos_async_options_t*, const logos_async_callbacks_t* cbs, logos_async_call_t* out) {
                auto* self = static_cast<MockRc*>(b->state);
                std::lock_guard<std::mutex> lock(self->mu);
                MockCall& c = self->prepared.emplace_back();
                c.complete = cbs->complete;
                c.user_data = cbs->user_data;
                c.method = m;
                c.params.assign(p, p + n);
                c.always_answered = self->answers;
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

// An event that carries a number.
inline std::vector<std::uint8_t> numbered(std::uint64_t n) {
    Detail d;
    d.path.emplace().push_back(::logos::invalid_params_path_segment{n});
    return encode_unchecked(d);
}
inline std::uint64_t number_of(const Detail& d) {
    return d.path.has_value() && !d.path->empty() && d.path->front().arm.index() == 1 ? std::get<1>(d.path->front().arm) : 0;
}

inline RouteRequest request(std::string key = {}) {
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
    // Another handle beside the live one, now: two renewals on demand, the second of which lets the next one do it again.
    void replace_handle(const RouteLease& lease) {
        rc.replace_handles(true);
        CHECK(lease.renew_now().has_value());
        rc.replace_handles(false);
        CHECK(lease.renew_now().has_value());
    }
    std::size_t replacements() {
        std::lock_guard<std::mutex> lock(replaced_mu);
        return replaced.size();
    }
};

// An executor whose loop the test runs itself. It can refuse what it is given.
struct Loop final : Executor {
    std::mutex mu;
    std::vector<Closure> queued;
    bool takes = true;

    bool post(Closure c) noexcept override {
        std::lock_guard<std::mutex> lock(mu);
        if (!takes) return false;
        queued.push_back(std::move(c));
        return true;
    }
    bool runs_on_this_thread() const noexcept override { return false; }
    void take(bool from_now) {
        std::lock_guard<std::mutex> lock(mu);
        takes = from_now;
    }
    std::size_t waiting() {
        std::lock_guard<std::mutex> lock(mu);
        return queued.size();
    }
    void run() {
        std::vector<Closure> now;
        {
            std::lock_guard<std::mutex> lock(mu);
            now.swap(queued);
        }
        for (Closure& c : now) c();
    }
};

// All that `e` was given until now has run. For a test that moves the clock: a try sets the next pause at its end.
inline bool drained(Executor& e) {
    const auto ran = std::make_shared<std::atomic<bool>>(false);
    return e.post([ran] { *ran = true; }) && eventually([&] { return ran->load(); });
}

// An instance whose module code runs on its module thread.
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

}  // namespace lease_mock

#endif  // LOGOS_TESTS_LEASE_MOCK_HPP
