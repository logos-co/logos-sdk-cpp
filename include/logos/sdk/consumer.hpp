// logos/sdk/consumer.hpp: C5 Consumer runtime — Runtime Control client, routes, subscriptions,
// `PreparedCall`, and C++20 coroutine `AsyncCall<Resp>` (stepSDK-plan.md §3.5, §4.2, §4.3).
//
// Enforces all INTERFACE §2.9 / §3.5 consumer invariants:
// - Release Case 1 (IF l.2043): destroying/releasing a `PreparedCall`, or releasing its route or closing
//   its route set, inside its own completion callback hands off `vtable->release` to the service thread
//   (never inline).
// - Release Case 2: discarding an un-awaited `AsyncCall<Resp>` wipes any marked response bytes.
// - Release Case 3 (IF l.2005): unreleased/forgotten calls, subscriptions, and routes stay in the
//   instance's `ReleaseSet` and are swept in phase order (calls -> subscriptions -> routes) at
//   destroy step 4 before `_MODULE_destroy` returns.
// - Release Case 4 (IF l.2039): `PreparedCallEntry::release_now()` waits for any active `submit` or
//   `cancel` (`in_op == 0`) before invoking `vtable->release`.
// - Fable C1: `AsyncCall<Resp>` ALWAYS resumes awaiting coroutines via `CompletionCell` posted
//   resume (module thread in confined mode, lazy service thread in shared mode), never inline in
//   the Runtime completion callback.
// - G339: `Subscription` enforces a bounded 1024-event delivery queue, delivered on a worker thread of
//   its own (shared mode) or on the module thread (confined mode); overflow drains already-queued events,
//   unsubscribes, and fires `on_end(ErrorCode::Module)`.
// - Plan §3.3: in confined mode the completions and the end reports run on the module thread too.
// - Handler rules (IF l.1480, l.1934-1940): sync RC/route calls are refused on a confined module
//   thread (`NOT_READY`), route operations inside that route's own handler are refused (`NOT_READY`),
//   dropping/releasing a route inside its own handler is deferred off-thread, and self-unsubscribing
//   a subscription inside its own event handler avoids self-join deadlock.
#ifndef LOGOS_SDK_CONSUMER_HPP
#define LOGOS_SDK_CONSUMER_HPP

#include "abi.hpp"
#include "cbor.hpp"
#include "codec.hpp"
#include "config.hpp"
#include "executor.hpp"
#include "expected.hpp"
#include "failure.hpp"
#include "guard.hpp"
#include "lease_term.hpp"
#include "owner.hpp"
#include "payload.hpp"
#include "provider.hpp"
#include "resume.hpp"
#include "runtime.hpp"
#include "schema.hpp"
#include "task.hpp"
#include "utf8.hpp"
#include "wipe.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(__APPLE__) || defined(__ANDROID__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__)
#include <stdlib.h>  // arc4random_buf
#elif defined(__linux__)
#include <unistd.h>  // getentropy (glibc 2.25, musl)
#elif defined(_WIN32)
#include "win32.hpp"  // BCryptGenRandom
#endif

LOGOS_SDK_BEGIN

// [G339] Default bounded pending-event queue capacity per subscription.
inline constexpr std::size_t kMaxSubscriptionDeliveries = 1024u;

// --- Additional ABI checks for consumer handles (INTERFACE §2.9.2, §5.2) -------------------------

namespace abi_check {

inline Result<void> check_route_handle(const logos_route_handle_t* h) {
    constexpr std::string_view what = "route handle";
    if (h == nullptr || h->vtable == nullptr) return unexpected(module_error("route handle: null vtable"));
    if (h->state == nullptr) return unexpected(module_error("route handle: null state"));
    const logos_route_vtable_t* v = h->vtable;
    constexpr std::size_t kExtent =
        offsetof(logos_route_vtable_t, observe_subscription_end) + sizeof(v->observe_subscription_end);
    if (auto r = versioned(what, v->abi_version, v->struct_size, kRouteVtableAbiVersion, kExtent); !r) return r;
    if (v->call == nullptr || v->release_response == nullptr || v->subscribe == nullptr ||
        v->unsubscribe == nullptr || v->release == nullptr || v->prepare_call == nullptr ||
        v->observe_end == nullptr || v->observe_subscription_end == nullptr) {
        return unexpected(module_error("route handle: null required operation"));
    }
    return {};
}

inline Result<void> check_async_call(const logos_async_call_t* c) {
    constexpr std::string_view what = "async call";
    if (c == nullptr || c->vtable == nullptr) return unexpected(module_error("async call: null vtable"));
    if (c->state == nullptr) return unexpected(module_error("async call: null state"));
    const logos_async_call_vtable_t* v = c->vtable;
    constexpr std::size_t kExtent = offsetof(logos_async_call_vtable_t, release) + sizeof(v->release);
    if (auto r = versioned(what, v->abi_version, v->struct_size, kAsyncCallAbiVersion, kExtent); !r) return r;
    if (v->submit == nullptr || v->cancel == nullptr || v->release == nullptr) {
        return unexpected(module_error("async call: null required operation"));
    }
    return {};
}

}  // namespace abi_check

// --- Type-erased callback wrappers (they build under -fno-exceptions too) ------------------------

namespace detail {
struct AnswersWaiter {};  // marks the SDK's own completion callback, which a coroutine waits for
}  // namespace detail

// One that holds a callable, or none; `unallocated` when there was no memory for the one given, which is
// refused where the callback is handed over: what is made without it would never tell.
class CompletionCallback {
public:
    CompletionCallback() noexcept = default;
    CompletionCallback(std::nullptr_t) noexcept {}
    CompletionCallback(const CompletionCallback&) = delete;
    CompletionCallback& operator=(const CompletionCallback&) = delete;
    CompletionCallback(CompletionCallback&& o) noexcept
        : box_(std::exchange(o.box_, nullptr)), answers_waiter_(o.answers_waiter_), unallocated_(o.unallocated_) {}
    CompletionCallback& operator=(CompletionCallback&& o) noexcept {
        if (this != &o) {
            delete box_;
            box_ = std::exchange(o.box_, nullptr);
            answers_waiter_ = o.answers_waiter_;
            unallocated_ = o.unallocated_;
        }
        return *this;
    }
    ~CompletionCallback() { delete box_; }

    template <class F>
        requires(!std::is_same_v<std::decay_t<F>, CompletionCallback> &&
                 !std::is_same_v<std::decay_t<F>, std::nullptr_t> &&
                 std::is_invocable_v<std::decay_t<F>&, Result<std::vector<std::uint8_t>>>)
    CompletionCallback(F&& f) noexcept(std::is_nothrow_constructible_v<std::decay_t<F>, F&&>) {
        using Fn = std::decay_t<F>;
        box_ = new (std::nothrow) Model<Fn>(std::forward<F>(f));
        unallocated_ = box_ == nullptr;
    }
    template <class F>
    CompletionCallback(detail::AnswersWaiter, F&& f) : CompletionCallback(std::forward<F>(f)) {
        answers_waiter_ = true;
    }

    explicit operator bool() const noexcept { return box_ != nullptr; }
    bool answers_waiter() const noexcept { return answers_waiter_; }
    bool unallocated() const noexcept { return unallocated_; }

    // Throws what the callback throws: the completion trampoline catches it (G611).
    void operator()(Result<std::vector<std::uint8_t>> r) {
        if (box_ != nullptr) box_->call(std::move(r));
    }

private:
    struct Concept {
        virtual ~Concept() = default;
        virtual void call(Result<std::vector<std::uint8_t>> r) = 0;
    };
    template <class Fn>
    struct Model final : Concept {
        Fn fn;
        template <class U>
        explicit Model(U&& u) : fn(std::forward<U>(u)) {}
        void call(Result<std::vector<std::uint8_t>> r) override { fn(std::move(r)); }
    };
    Concept* box_ = nullptr;
    bool answers_waiter_ = false;
    bool unallocated_ = false;
};

namespace detail {
// What the SDK's own typed event callback returns: `no` when the event did not decode.
enum class EventDecoded : bool { no, yes };
}  // namespace detail

class EventCallback {  // as `CompletionCallback`
public:
    EventCallback() noexcept = default;
    EventCallback(std::nullptr_t) noexcept {}
    EventCallback(const EventCallback&) = delete;
    EventCallback& operator=(const EventCallback&) = delete;
    EventCallback(EventCallback&& o) noexcept
        : box_(std::exchange(o.box_, nullptr)), unallocated_(o.unallocated_) {}
    EventCallback& operator=(EventCallback&& o) noexcept {
        if (this != &o) {
            delete box_;
            box_ = std::exchange(o.box_, nullptr);
            unallocated_ = o.unallocated_;
        }
        return *this;
    }
    ~EventCallback() { delete box_; }

    template <class F>
        requires(!std::is_same_v<std::decay_t<F>, EventCallback> &&
                 !std::is_same_v<std::decay_t<F>, std::nullptr_t> &&
                 std::is_invocable_v<std::decay_t<F>&, std::vector<std::uint8_t>>)
    EventCallback(F&& f) noexcept(std::is_nothrow_constructible_v<std::decay_t<F>, F&&>) {
        using Fn = std::decay_t<F>;
        box_ = new (std::nothrow) Model<Fn>(std::forward<F>(f));
        unallocated_ = box_ == nullptr;
    }

    explicit operator bool() const noexcept { return box_ != nullptr; }
    bool unallocated() const noexcept { return unallocated_; }

    // `no` only from the SDK's own typed callback.
    detail::EventDecoded operator()(std::vector<std::uint8_t> bytes) {
        return box_ != nullptr ? box_->call(std::move(bytes)) : detail::EventDecoded::yes;
    }

private:
    struct Concept {
        virtual ~Concept() = default;
        virtual detail::EventDecoded call(std::vector<std::uint8_t> bytes) = 0;
    };
    template <class Fn>
    struct Model final : Concept {
        Fn fn;
        template <class U>
        explicit Model(U&& u) : fn(std::forward<U>(u)) {}
        detail::EventDecoded call(std::vector<std::uint8_t> bytes) override {
            if constexpr (std::is_same_v<std::invoke_result_t<Fn&, std::vector<std::uint8_t>>, detail::EventDecoded>) {
                return fn(std::move(bytes));
            } else {
                fn(std::move(bytes));
                return detail::EventDecoded::yes;
            }
        }
    };
    Concept* box_ = nullptr;
    bool unallocated_ = false;
};

// Shared copyable end callback (e.g. shared across multiple routes opened with `AllRuntimeVisible`).
class EndCallback {
public:
    EndCallback() noexcept = default;
    EndCallback(std::nullptr_t) noexcept {}

    template <class F>
        requires(!std::is_same_v<std::decay_t<F>, EndCallback> &&
                 !std::is_same_v<std::decay_t<F>, std::nullptr_t> &&
                 std::is_invocable_v<std::decay_t<F>&, ErrorCode>)
    EndCallback(F&& f) {
        using Fn = std::decay_t<F>;
        box_ = std::make_shared<Model<Fn>>(std::forward<F>(f));
    }

    explicit operator bool() const noexcept { return box_ != nullptr; }

    void operator()(ErrorCode reason) const {
        if (box_ != nullptr) box_->call(reason);
    }

private:
    struct Concept {
        virtual ~Concept() = default;
        virtual void call(ErrorCode reason) = 0;
    };
    template <class Fn>
    struct Model final : Concept {
        Fn fn;
        template <class U>
        explicit Model(U&& u) : fn(std::forward<U>(u)) {}
        void call(ErrorCode reason) override { fn(reason); }
    };
    std::shared_ptr<Concept> box_;
};

class SubEndCallback {
public:
    SubEndCallback() noexcept = default;
    SubEndCallback(std::nullptr_t) noexcept {}

    template <class F>
        requires(!std::is_same_v<std::decay_t<F>, SubEndCallback> &&
                 !std::is_same_v<std::decay_t<F>, std::nullptr_t> &&
                 std::is_invocable_v<std::decay_t<F>&, logos_subscription_id_t, ErrorCode>)
    SubEndCallback(F&& f) {
        using Fn = std::decay_t<F>;
        box_ = std::make_shared<Model<Fn>>(std::forward<F>(f));
    }

    explicit operator bool() const noexcept { return box_ != nullptr; }

    void operator()(logos_subscription_id_t sub_id, ErrorCode reason) const {
        if (box_ != nullptr) box_->call(sub_id, reason);
    }

private:
    struct Concept {
        virtual ~Concept() = default;
        virtual void call(logos_subscription_id_t sub_id, ErrorCode reason) = 0;
    };
    template <class Fn>
    struct Model final : Concept {
        Fn fn;
        template <class U>
        explicit Model(U&& u) : fn(std::forward<U>(u)) {}
        void call(logos_subscription_id_t sub_id, ErrorCode reason) override { fn(sub_id, reason); }
    };
    std::shared_ptr<Concept> box_;
};

// --- Checked encode/decode helpers for consumer calls --------------------------------------------

template <class Req>
inline Result<std::vector<std::uint8_t>> encode_checked_request(const Req& req, bool sensitive = false) {
    auto enc = ::logos::sdk::encode(req, sensitive);
    if (!enc) return unexpected(Failure(ErrorCode::InvalidParams, "request does not match its schema"));
    return std::move(*enc);
}

template <class Resp>
inline Result<Resp> decode_checked_response(std::span<const std::uint8_t> bytes, bool sensitive = false) {
    auto dec = ::logos::sdk::decode<Resp>(bytes, sensitive);
    const WipeAtEnd wipe_dec(dec, sensitive);
    if (!dec) return unexpected(module_error("response does not match its schema"));
    return std::move(*dec);
}

template <class Ev>
inline Result<Ev> decode_checked_event(std::span<const std::uint8_t> bytes, bool sensitive = false) {
    auto dec = ::logos::sdk::decode<Ev>(bytes, sensitive);
    const WipeAtEnd wipe_dec(dec, sensitive);
    if (!dec) return unexpected(module_error("event payload does not match its schema"));
    return std::move(*dec);
}

// [S1-C5] Wire event names of `logos.runtime_control` (matching `gen/logos_runtime_control.hpp`).
namespace rc_event {
inline constexpr std::string_view kConfigurationStateChanged =
    "logos.runtime_control.configuration_state_changed_event";
inline constexpr std::string_view kExecutionStateChanged = "logos.runtime_control.execution_state_changed_event";
inline constexpr std::string_view kInventoryChanged = "logos.runtime_control.inventory_changed_event";
inline constexpr std::string_view kModuleStateChanged = "logos.runtime_control.module_state_changed_event";
inline constexpr std::string_view kPermissionSettingsChanged =
    "logos.runtime_control.permission_settings_changed_event";
inline constexpr std::string_view kRouteStateChanged = "logos.runtime_control.route_state_changed_event";
}  // namespace rc_event

namespace detail {
// One fixed line: the event's name, never its payload.
inline void note_undecodable_event(std::string_view event) noexcept {
    const std::string_view e = clip_utf8(event, kMaxMethodInText);
    std::fprintf(stderr, "logos-sdk-cpp: an event `%.*s` does not decode as its type; its subscription ends\n",
                 static_cast<int>(e.size()), e.data());
}
}  // namespace detail

// --- Route control data types (wire-identical to logos.runtime_control) --------------------------

enum class RouteCardinality : std::uint8_t {
    Single = 0,
    AllRuntimeVisible = 1,
};

enum class RouteState : std::uint8_t {
    Ready = 0,
    Closed = 1,
    Failed = 2,
    Revoked = 3,
    Establishing = 4,
};

// [SPEC RUNTIME l.2922-2937] A route's method and event scope: each list holds declaration roots of the
// selected contract (a generated client's `method_root_*` and `event_root_*`); an absent list permits every
// declaration of its kind, an empty one none. Build each present list with `access_list`.
struct RouteAccess {
    std::optional<std::vector<std::array<std::uint8_t, 32>>> methods;
    std::optional<std::vector<std::array<std::uint8_t, 32>>> publish_events;
    std::optional<std::vector<std::array<std::uint8_t, 32>>> subscribe_events;
};

// [SPEC RUNTIME l.2932-2933] One `route_access` list from declaration roots, strictly ascending in the
// bytewise order of each element's deterministic-CBOR encoding and without duplicates: the Runtime refuses
// any other list with INVALID_PARAMS and never sorts one. Every root encodes as the same two-byte head
// (a 32-byte bstr) and then its bytes, so the encodings order as the roots do.
inline std::vector<std::array<std::uint8_t, 32>> access_list(
    std::initializer_list<std::array<std::uint8_t, 32>> roots) {
    std::vector<std::array<std::uint8_t, 32>> out(roots.begin(), roots.end());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

struct RouteProviderAddress {
    std::string provider;
    std::optional<std::string> runtime_instance_id;
};

struct RouteRequest {
    std::string request_key;
    RouteCardinality cardinality = RouteCardinality::Single;
    std::array<std::uint8_t, 32> contract_root{};
    std::vector<std::uint8_t> schema_cbor;
    RouteAccess access;
    std::optional<RouteProviderAddress> provider;
};

enum class RenewalSessionOutcome : std::uint8_t {
    Continued = 0,
    NotContinued = 1,
    Unconfirmed = 2,
};

// [SPEC RUNTIME §9.3.2] Decoded `logos.runtime_control.renewal_session_outcome` closed CBOR map.
struct RenewalSession {
    RenewalSessionOutcome outcome = RenewalSessionOutcome::Unconfirmed;
    std::uint64_t revision = 0u;
    std::uint64_t expires_at = 0u;
    std::uint64_t valid_for_ms = 0u;
    friend bool operator==(const RenewalSession&, const RenewalSession&) = default;
};

struct RouteRecordSummary {
    std::string route_id;
    std::string module;
    RouteState state = RouteState::Ready;
    std::optional<std::uint64_t> expires_at;
    bool has_invocation = false;
    std::optional<RenewalSession> session;
};

// --- PreparedCall & AsyncCall<Resp> (§3.5 Cases 1-4, Fable C1, S7) -------------------------------

namespace detail {

template <class F>
class AtEnd {
public:
    explicit AtEnd(F f) noexcept : f_(std::move(f)) {}
    AtEnd(const AtEnd&) = delete;
    AtEnd& operator=(const AtEnd&) = delete;
    ~AtEnd() { f_(); }

private:
    F f_;
};

struct RawCallOutcome {
    Result<std::vector<std::uint8_t>> result;
    bool sensitive = false;

    RawCallOutcome() noexcept : result(unexpected(Failure(ErrorCode::Module))), sensitive(false) {}
    RawCallOutcome(Result<std::vector<std::uint8_t>> r, bool s) noexcept
        : result(std::move(r)), sensitive(s) {}
    RawCallOutcome(const RawCallOutcome&) = delete;
    RawCallOutcome& operator=(const RawCallOutcome&) = delete;
    RawCallOutcome(RawCallOutcome&& o) noexcept
        : result(std::move(o.result)), sensitive(std::exchange(o.sensitive, false)) {}
    RawCallOutcome& operator=(RawCallOutcome&& o) noexcept {
        if (this != &o) {
            wipe_now();
            result = std::move(o.result);
            sensitive = std::exchange(o.sensitive, false);
        }
        return *this;
    }
    ~RawCallOutcome() { wipe_now(); }

    void wipe_now() noexcept {
        if (sensitive && result.has_value()) wipe(*result);
        sensitive = false;
    }
};

// [plan §3.4 l.797; G612] None of the module's callbacks begins on a failed instance. The SDK's own part
// of each is made all the same: its owner, its subscription's end, the answer to who waits for a call.
inline bool instance_failed(const InstanceCore* core) noexcept { return core != nullptr && core->failed.failed(); }

// [ROUTE-LEASE R11] Set by a release of a remote binding that cannot wait, or by its owner's destructor: from then on
// no handler and no callback of the module begins for what was made over that binding. Null for everything else.
using Silence = std::shared_ptr<const std::atomic<bool>>;
inline bool silenced(const Silence& s) noexcept { return s != nullptr && s->load(std::memory_order_acquire); }

// [plan §3.3; G339] The callbacks of one call, subscription or route of a confined instance: each is
// posted to the module thread, never run on the Runtime's. After `close` none begins; it waits for the
// one that runs, unless this is the module thread, where that one is a frame of the caller's own. A post
// the module thread refuses or drops (destroy, G440) never runs. One for a failed instance does: it looks
// at `instance_failed` before it calls the module.
class ModuleCallbacks {
public:
    static std::shared_ptr<ModuleCallbacks> for_core(const InstanceCore* core) {
        if (core == nullptr || !core->confined || !core->module_thread) return nullptr;
        return std::make_shared<ModuleCallbacks>(core->module_thread);
    }

    explicit ModuleCallbacks(std::shared_ptr<ModuleThreadState> thread) noexcept : thread_(std::move(thread)) {}

    template <class F>
    static void post(const std::shared_ptr<ModuleCallbacks>& self, F&& fn) noexcept {
        catch_all([&] {
            (void)self->thread_->post_system(Closure([self, f = std::forward<F>(fn)]() mutable {
                if (!self->enter()) return;
                {
                    const InOperation here;
                    catch_all([&] { f(); });
                }
                self->leave();
            }));
        });
    }

    void close() noexcept {
        std::unique_lock<std::mutex> lock(mu_);
        closed_ = true;
        if (running_ == 0) {
            done_.store(true, std::memory_order_release);
            return;
        }
        if (thread_->runs_on_this_thread()) return;
        cv_.wait(lock, [this] { return running_ == 0; });
        done_.store(true, std::memory_order_release);
    }

    bool is_done() const noexcept { return done_.load(std::memory_order_acquire); }

private:
    bool enter() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) return false;
        ++running_;
        return true;
    }
    void leave() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        --running_;
        if (closed_ && running_ == 0) done_.store(true, std::memory_order_release);
        cv_.notify_all();
    }

    std::shared_ptr<ModuleThreadState> thread_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::size_t running_ = 0;
    bool closed_ = false;
    std::atomic<bool> done_{false};
};

// The calls that a route's or a route set's release must still release.
class OpenCalls {
public:
    void add(std::uint64_t id) {
        std::lock_guard<std::mutex> lock(mu_);
        ids_.insert(id);
    }
    void remove(std::uint64_t id) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        ids_.erase(id);
    }
    std::unordered_set<std::uint64_t> take() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return std::exchange(ids_, {});
    }
    std::size_t size() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return ids_.size();
    }

private:
    mutable std::mutex mu_;
    std::unordered_set<std::uint64_t> ids_;
};

struct ConsumerCallBox {
    std::uint64_t call_id = 0;
    std::uint64_t route_id = 0;      // none for a Runtime Control call
    std::uint64_t remote_rc_id = 0;  // non-zero for a call on an acquired remote RC binding (IFC-0506)
    std::shared_ptr<OpenCalls> open;
    CompletionCallback on_done;
    // [S1-C1] Optional pre-post completion hook executed on the Runtime completion worker before
    // any `ModuleCallbacks::post` or `CompletionCell::complete` (used for off-thread route
    // materialization so confined module threads and resume executors never block).
    CompletionCallback on_worker;
    InstanceCore* core = nullptr;
    Silence silence;
    bool sensitive = false;
    std::atomic<bool> completed{false};
    std::shared_ptr<ModuleCallbacks> callbacks;  // confined mode

    ConsumerCallBox() = default;
    ConsumerCallBox(const ConsumerCallBox&) = delete;
    ConsumerCallBox& operator=(const ConsumerCallBox&) = delete;
    // The box goes once the call's `release` has returned, and no completion comes any more. A coroutine that waits for
    // one waits for a submitted call, and the release of that is its local cancellation (IF l.2041, l.2024).
    ~ConsumerCallBox() {
        if (callbacks) callbacks->close();
        if (open) open->remove(call_id);
        if (on_done && on_done.answers_waiter()) {
            RawCallOutcome out(
                unexpected(Failure(ErrorCode::Cancelled, "async call released without a completion")), false);
            run(core, silence, on_done, out);
        }
    }

    // [SPEC INTERFACE §2.9.2, l.2043] Completion trampoline: copies response bytes, releases the
    // runtime's response owner immediately, marks this thread as inside `call_id`'s completion so
    // any re-entrant release of the call hands off to the service thread (Case 1), and
    // catches any exception thrown by the user callback.
    static void on_complete(void* user_data, logos_result_t result, const std::uint8_t* response_cbor,
                            std::size_t response_cbor_len, logos_response_owner_t owner) noexcept {
        const GuardedScope guarded;
        ResponseOwner guard_owner(owner);
        auto* box = static_cast<ConsumerCallBox*>(user_data);
        if (box == nullptr) return;
        // Outlives the callback, which may hold the last reference to the call, the route or the route set.
        const ActiveCompletionGuard comp_guard(box->call_id, box->route_id);
        const ActiveRemoteRcCallbackGuard remote_guard(box->remote_rc_id);
        if (box->completed.exchange(true, std::memory_order_acq_rel)) return;

        Result<std::vector<std::uint8_t>> outcome = unexpected(Failure(ErrorCode::Module));
        catch_all([&] {
            auto st = abi_check::read_status(result);
            if (!st) {
                outcome = unexpected(std::move(st).error());
                return;
            }
            if (response_cbor_len == 0 || response_cbor == nullptr) {
                outcome = unexpected(module_error("async completion returned empty OK response"));
                return;
            }
            std::vector<std::uint8_t> bytes(response_cbor, response_cbor + response_cbor_len);
            outcome = std::move(bytes);
        });
        // Release runtime response buffer before invoking user callback.
        guard_owner.clear();

        RawCallOutcome out(std::move(outcome), box->sensitive);
        CompletionCallback worker = std::move(box->on_worker);
        CompletionCallback cb = std::move(box->on_done);
        if (worker) {
            if (instance_failed(box->core)) {
                if (cb && cb.answers_waiter()) {
                    out = RawCallOutcome(
                        unexpected(Failure(ErrorCode::Module, std::string(kFailedInstanceText))), false);
                    run(box->core, box->silence, cb, out);
                }
                return;
            }
            if (!catch_all([&] { worker(std::move(out.result)); })) {
                if (box->core != nullptr) box->core->mark_failed_and_report("async_completion", /*deferred=*/true);
            }
            return;
        }
        if (!cb) return;
        // The answer to a coroutine runs none of the module's code, only posts the resume. It must not wait on the
        // module thread, where the release of the call would drop it.
        if (box->callbacks && !cb.answers_waiter()) {
            // It names its route: the route's release waits for it here too, so it is deferred inside it.
            ModuleCallbacks::post(box->callbacks, [core = box->core, silence = box->silence, id = box->call_id,
                                                   route = box->route_id, remote_rc_id = box->remote_rc_id,
                                                   cb = std::move(cb), out = std::move(out)]() mutable {
                const ActiveCompletionGuard posted(id, route);
                const ActiveRemoteRcCallbackGuard posted_remote(remote_rc_id);
                run(core, silence, cb, out);
            });
            return;
        }
        run(box->core, box->silence, cb, out);
    }

    static void run(InstanceCore* core, const Silence& silence, CompletionCallback& cb, RawCallOutcome& out) noexcept {
        if (silenced(silence) && !cb.answers_waiter()) return;
        if (instance_failed(core)) {
            if (!cb.answers_waiter()) return;
            out = RawCallOutcome(unexpected(Failure(ErrorCode::Module, std::string(kFailedInstanceText))), false);
        }
        if (!catch_all([&] { cb(std::move(out.result)); })) {
            if (core != nullptr) core->mark_failed_and_report("async_completion", /*deferred=*/true);
        }
    }
};

}  // namespace detail

// Move-only RAII handle for a prepared consumer async call (§3.5 Cases 1-4).
// [SPEC INTERFACE l.2041] Releasing or destroying the handle of a submitted call before its completion ran
// cancels the call. So keep the handle until then, or until the instance is destroyed: a call that is submitted
// and dropped at once may never reach its provider.
class PreparedCall {
public:
    PreparedCall() noexcept = default;
    PreparedCall(std::shared_ptr<ReleaseSet> release_set, Executor* handoff_exec, std::uint64_t call_id,
                 std::shared_ptr<PreparedCallEntry> entry) noexcept
        : release_set_(std::move(release_set)),
          handoff_exec_(handoff_exec),
          call_id_(call_id),
          entry_(std::move(entry)) {}

    PreparedCall(const PreparedCall&) = delete;
    PreparedCall& operator=(const PreparedCall&) = delete;

    PreparedCall(PreparedCall&& o) noexcept
        : release_set_(std::move(o.release_set_)),
          handoff_exec_(std::exchange(o.handoff_exec_, nullptr)),
          call_id_(std::exchange(o.call_id_, 0)),
          entry_(std::move(o.entry_)) {}

    PreparedCall& operator=(PreparedCall&& o) noexcept {
        if (this != &o) {
            release();
            release_set_ = std::move(o.release_set_);
            handoff_exec_ = std::exchange(o.handoff_exec_, nullptr);
            call_id_ = std::exchange(o.call_id_, 0);
            entry_ = std::move(o.entry_);
        }
        return *this;
    }

    ~PreparedCall() { release(); }

    Result<void> submit() noexcept {
        if (call_id_ == 0 || !entry_) {
            return unexpected(Failure(ErrorCode::NotReady, "async call already released"));
        }
        return entry_->submit_now();
    }

    void cancel() noexcept {
        if (call_id_ != 0 && entry_) entry_->cancel_now();
    }

    // [§3.5 Case 1, Case 4; Fable S7; IF l.2039, l.2043]
    // Idempotent release. Where another thread releases the call, it returns after that, unless somebody may be waiting
    // for this thread (`may_be_waited_for`). If invoked from inside this call's own completion callback (Case 1), hands
    // off `release_one` to `handoff_exec_` rather than calling `vtable->release` inline.
    // If `handoff_exec_` refuses (teardown), the entry remains in `release_set_` for destroy step 4.
    void release() noexcept {
        const std::uint64_t id = std::exchange(call_id_, 0);
        entry_.reset();
        auto set = std::move(release_set_);
        Executor* ex = std::exchange(handoff_exec_, nullptr);
        if (id == 0 || !set) return;
        if (detail::is_in_completion_of(id)) {
            if (ex != nullptr) {
                (void)ex->post(Closure([s = std::move(set), id] { s->release_one(id); }));
            }
            return;
        }
        set->release_and_wait(id);
    }

    std::uint64_t id() const noexcept { return call_id_; }
    explicit operator bool() const noexcept { return call_id_ != 0; }

private:
    std::shared_ptr<ReleaseSet> release_set_;
    Executor* handoff_exec_ = nullptr;
    std::uint64_t call_id_ = 0;
    std::shared_ptr<PreparedCallEntry> entry_;
};

namespace detail {
inline Result<RouteRecordSummary> parse_renew_response(std::span<const std::uint8_t> raw);
inline Result<RouteState> parse_close_response(std::span<const std::uint8_t> raw);

template <class Resp>
inline Result<Resp> decode_async_response(std::span<const std::uint8_t> bytes, bool sensitive) {
    if constexpr (std::is_same_v<Resp, RouteRecordSummary>) {
        (void)sensitive;
        return parse_renew_response(bytes);
    } else if constexpr (std::is_same_v<Resp, RouteState>) {
        (void)sensitive;
        return parse_close_response(bytes);
    } else {
        return decode_checked_response<Resp>(bytes, sensitive);
    }
}
}  // namespace detail

// Move-only C++20 coroutine awaitable for an in-flight typed consumer call (Fable C1; §3.5 Cases 1-4).
// Always resumes awaiting coroutines via posted resume (`CompletionCell`) on the module thread
// (confined mode) or lazy service thread (shared mode) — NEVER inline in the completion callback.
template <class Resp>
class AsyncCall {
public:
    explicit AsyncCall(Result<Resp> immediate) noexcept : immediate_(std::move(immediate)) {}

    AsyncCall(PreparedCall call, std::shared_ptr<CompletionCell<detail::RawCallOutcome>> cell) noexcept
        : call_(std::move(call)), cell_(std::move(cell)) {}

    AsyncCall(const AsyncCall&) = delete;
    AsyncCall& operator=(const AsyncCall&) = delete;

    AsyncCall(AsyncCall&& o) noexcept
        : call_(std::move(o.call_)), cell_(std::move(o.cell_)), immediate_(std::move(o.immediate_)) {}

    AsyncCall& operator=(AsyncCall&& o) noexcept {
        if (this != &o) {
            drop();
            call_ = std::move(o.call_);
            cell_ = std::move(o.cell_);
            immediate_ = std::move(o.immediate_);
        }
        return *this;
    }

    ~AsyncCall() { drop(); }

    void cancel() noexcept {
        if (call_.has_value()) call_->cancel();
    }

    // The failure it was made with when it never became a call (its preparation or submission was refused): a typed
    // client on a lease retries one of those (ROUTE-LEASE R7).
    std::optional<ErrorCode> immediate_failure() const noexcept {
        if (immediate_.has_value() && !immediate_->has_value()) return immediate_->error().code;
        return std::nullopt;
    }

    // Cancels and releases the underlying call; destroying `cell_` wipes any un-awaited marked
    // response bytes via `~RawCallOutcome()` (§3.5 Case 2). A coroutine that awaits the call takes its answer from
    // the cell.
    void cancel_and_release() noexcept {
        if (call_.has_value()) {
            call_->cancel();
            call_->release();
            call_.reset();
        }
        if (cell_ && !cell_->awaited()) cell_.reset();
    }

    struct Awaiter {
        AsyncCall* self;
        std::optional<CompletionCell<detail::RawCallOutcome>::Awaiter> inner;

        explicit Awaiter(AsyncCall* s) noexcept : self(s) {
            if (!self->immediate_.has_value() && self->cell_) inner.emplace(self->cell_->operator co_await());
        }

        bool await_ready() const noexcept {
            return self->immediate_.has_value() || !inner.has_value() || inner->await_ready();
        }

        bool await_suspend(std::coroutine_handle<> h) noexcept {
            if (!inner.has_value()) return false;
            return inner->await_suspend(h);
        }

        Result<Resp> await_resume() {
            if (self->call_.has_value()) {
                self->call_->release();
                self->call_.reset();
            }
            if (self->immediate_.has_value()) {
                Result<Resp> out = std::move(*self->immediate_);
                self->immediate_.reset();
                return out;
            }
            if (!inner.has_value()) {
                return unexpected(Failure(ErrorCode::Module, "AsyncCall has no completion cell"));
            }
            detail::RawCallOutcome raw = inner->await_resume();
            inner.reset();
            self->cell_.reset();
            if (!raw.result) return unexpected(std::move(raw.result).error());
            return detail::decode_async_response<Resp>(*raw.result, raw.sensitive);
        }
    };

    Awaiter operator co_await() & noexcept { return Awaiter{this}; }
    Awaiter operator co_await() && noexcept { return Awaiter{this}; }

private:
    // A coroutine that still awaits it, in a frame that stays, would be resumed into a call that is gone.
    void drop() noexcept {
        if (cell_) cell_->abandon();
        cancel_and_release();
        cell_.reset();
    }

    std::optional<PreparedCall> call_;
    std::shared_ptr<CompletionCell<detail::RawCallOutcome>> cell_;
    std::optional<Result<Resp>> immediate_;
};

// Specialization for raw byte responses (`AsyncCall<std::vector<std::uint8_t>>`).
template <>
class AsyncCall<std::vector<std::uint8_t>> {
public:
    explicit AsyncCall(Result<std::vector<std::uint8_t>> immediate) noexcept : immediate_(std::move(immediate)) {}

    AsyncCall(PreparedCall call, std::shared_ptr<CompletionCell<detail::RawCallOutcome>> cell) noexcept
        : call_(std::move(call)), cell_(std::move(cell)) {}

    AsyncCall(const AsyncCall&) = delete;
    AsyncCall& operator=(const AsyncCall&) = delete;
    AsyncCall(AsyncCall&& o) noexcept
        : call_(std::move(o.call_)), cell_(std::move(o.cell_)), immediate_(std::move(o.immediate_)) {}
    AsyncCall& operator=(AsyncCall&& o) noexcept {
        if (this != &o) {
            drop();
            call_ = std::move(o.call_);
            cell_ = std::move(o.cell_);
            immediate_ = std::move(o.immediate_);
        }
        return *this;
    }
    ~AsyncCall() { drop(); }

    void cancel() noexcept {
        if (call_.has_value()) call_->cancel();
    }

    void cancel_and_release() noexcept {
        if (call_.has_value()) {
            call_->cancel();
            call_->release();
            call_.reset();
        }
        if (cell_ && !cell_->awaited()) cell_.reset();
    }

    struct Awaiter {
        AsyncCall* self;
        std::optional<CompletionCell<detail::RawCallOutcome>::Awaiter> inner;

        explicit Awaiter(AsyncCall* s) noexcept : self(s) {
            if (!self->immediate_.has_value() && self->cell_) inner.emplace(self->cell_->operator co_await());
        }

        bool await_ready() const noexcept {
            return self->immediate_.has_value() || !inner.has_value() || inner->await_ready();
        }

        bool await_suspend(std::coroutine_handle<> h) noexcept {
            if (!inner.has_value()) return false;
            return inner->await_suspend(h);
        }

        Result<std::vector<std::uint8_t>> await_resume() {
            if (self->call_.has_value()) {
                self->call_->release();
                self->call_.reset();
            }
            if (self->immediate_.has_value()) {
                Result<std::vector<std::uint8_t>> out = std::move(*self->immediate_);
                self->immediate_.reset();
                return out;
            }
            if (!inner.has_value()) {
                return unexpected(Failure(ErrorCode::Module, "AsyncCall has no completion cell"));
            }
            detail::RawCallOutcome raw = inner->await_resume();
            inner.reset();
            self->cell_.reset();
            raw.sensitive = false;  // caller now owns the bytes
            return std::move(raw.result);
        }
    };

    Awaiter operator co_await() & noexcept { return Awaiter{this}; }
    Awaiter operator co_await() && noexcept { return Awaiter{this}; }

private:
    // A coroutine that still awaits it, in a frame that stays, would be resumed into a call that is gone.
    void drop() noexcept {
        if (cell_) cell_->abandon();
        cancel_and_release();
        cell_.reset();
    }

    std::optional<PreparedCall> call_;
    std::shared_ptr<CompletionCell<detail::RawCallOutcome>> cell_;
    std::optional<Result<std::vector<std::uint8_t>>> immediate_;
};

// --- Forward declarations for Subscription, Route, RouteSet --------------------------------------

class Subscription;
class Route;
class RouteSet;

namespace detail {

struct RouteShared;
struct RcSubHub;
struct RemoteRcShared;
inline bool remote_rc_enter_op(RemoteRcShared& r, bool allow_during_closing) noexcept;
inline void remote_rc_leave_op(RemoteRcShared& r) noexcept;
inline std::uint64_t remote_rc_id_of(const RemoteRcShared& r) noexcept;

// What a prepared Runtime Control call of a route set outlives. A lease's open goes on after the set's close, since
// only its answer names the route that is to be closed then; the lease's `close_route` also begins while the release of
// a remote binding is under way (ROUTE-LEASE R11).
enum class CallOutlives : std::uint8_t { Nothing, SetClose, BindingRelease };

// [SPEC INTERFACE §5.2, IFC-0507] Active-operation guard for an acquired remote Runtime Control binding.
// Refuses new operations with `NOT_READY` once `release` has started, holds `RemoteRcShared` alive for the
// duration of the vtable call, and marks the thread as inside an operation of that remote binding so a
// re-entrant `RemoteRuntimeControl::release()` defers onto `handoff_exec` rather than deadlocking.
struct RemoteBindingUse {
    std::shared_ptr<RemoteRcShared> held;
    std::optional<ActiveRemoteRcCallbackGuard> cb_guard;
    bool ok = true;

    RemoteBindingUse(const std::weak_ptr<RemoteRcShared>& weak, bool is_remote,
                     bool allow_during_closing = false) noexcept {
        if (!is_remote) return;
        held = weak.lock();
        if (!held) {
            ok = false;
            return;
        }
        if (!remote_rc_enter_op(*held, allow_during_closing)) {
            held.reset();
            ok = false;
            return;
        }
        cb_guard.emplace(remote_rc_id_of(*held));
    }
    RemoteBindingUse(const RemoteBindingUse&) = delete;
    RemoteBindingUse& operator=(const RemoteBindingUse&) = delete;
    ~RemoteBindingUse() {
        cb_guard.reset();
        if (held) remote_rc_leave_op(*held);
    }
    explicit operator bool() const noexcept { return ok; }
    static Failure refusal() { return Failure(ErrorCode::NotReady, "remote Runtime Control binding is released"); }
};

// [S1-C2, S1-C3] Process-local monotonic token -> `std::weak_ptr<T>` registry for C binding
// callbacks (`observe_subscription_end` and Runtime Control `subscribe` event handlers) whose
// `user_data` lifetime outlives or can race object teardown. Supports self-drain when `unregister`
// runs on the trampoline thread itself (e.g., `~RcSubHub` triggered when a `from_raw` `RouteSet`
// drops on another thread while the trampoline held the last `shared_ptr`).
template <class T>
class TokenRegistry {
public:
    static TokenRegistry& instance() noexcept {
        // Intentionally leaked process-lifetime registry so late C callbacks during shutdown never
        // observe a destroyed mutex or map.
        static TokenRegistry* const reg = new TokenRegistry();
        return *reg;
    }

    std::uintptr_t register_object(const std::shared_ptr<T>& obj) {
        std::lock_guard<std::mutex> lock(mu_);
        std::uintptr_t tok = next_++;
        if (tok == 0) tok = next_++;
        slots_.emplace(tok, Slot{obj, 0u, false});
        return tok;
    }

    class Scope {
    public:
        explicit Scope(TokenRegistry& reg, std::uintptr_t tok) noexcept : reg_(nullptr), tok_(0) {
            if (tok == 0) return;
            std::shared_ptr<T> obj = reg.acquire(tok);
            if (!obj) return;
            reg_ = &reg;
            tok_ = tok;
            obj_ = std::move(obj);
            active_stack().push(tok_);
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        ~Scope() {
            if (reg_ == nullptr) return;
            // Drop the `shared_ptr` BEFORE popping `tok_` and decrementing `active`,
            // so if this scope held the last reference and `~T()` calls `unregister(tok_)`,
            // `unregister` detects the self-drain (even across nested scopes of `T`) and does not deadlock.
            obj_.reset();
            active_stack().pop();
            reg_->leave(tok_);
        }
        T* get() const noexcept { return obj_.get(); }
        const std::shared_ptr<T>& shared() const noexcept { return obj_; }
        explicit operator bool() const noexcept { return obj_ != nullptr; }

    private:
        TokenRegistry* reg_ = nullptr;
        std::uintptr_t tok_ = 0;
        std::shared_ptr<T> obj_;
    };

    bool is_active_on_this_thread(std::uintptr_t tok) const noexcept {
        if (tok == 0) return false;
        return active_stack().contains(tok);
    }

    void unregister(std::uintptr_t tok) noexcept {
        if (tok == 0) return;
        std::unique_lock<std::mutex> lock(mu_);
        auto it = slots_.find(tok);
        if (it == slots_.end()) return;
        it->second.erased = true;
        if (it->second.active == 0) {
            slots_.erase(it);
            return;
        }
        if (is_active_on_this_thread(tok)) return;  // self-drain: `leave()` erases when `active` hits 0
        cv_.wait(lock, [&] {
            auto cur = slots_.find(tok);
            return cur == slots_.end() || cur->second.active == 0;
        });
        slots_.erase(tok);
    }

private:
    struct ActiveStack {
        std::array<std::uintptr_t, 16> inline_toks{};
        std::size_t depth = 0;
        std::vector<std::uintptr_t> overflow;
        void push(std::uintptr_t t) noexcept {
            if (depth < inline_toks.size()) {
                inline_toks[depth] = t;
            } else {
                catch_all([&] { overflow.push_back(t); });
            }
            ++depth;
        }
        void pop() noexcept {
            if (depth == 0) return;
            --depth;
            if (depth >= inline_toks.size() && !overflow.empty()) overflow.pop_back();
        }
        bool contains(std::uintptr_t t) const noexcept {
            const std::size_t n_in = depth < inline_toks.size() ? depth : inline_toks.size();
            for (std::size_t i = 0; i < n_in; ++i) {
                if (inline_toks[i] == t) return true;
            }
            for (std::uintptr_t v : overflow) {
                if (v == t) return true;
            }
            return false;
        }
    };

    static ActiveStack& active_stack() noexcept {
        static thread_local ActiveStack s;
        return s;
    }

    struct Slot {
        std::weak_ptr<T> weak;
        std::size_t active = 0;
        bool erased = false;
    };

    std::shared_ptr<T> acquire(std::uintptr_t tok) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = slots_.find(tok);
        if (it == slots_.end() || it->second.erased) return {};
        auto obj = it->second.weak.lock();
        if (!obj) return {};
        ++it->second.active;
        return obj;
    }

    void leave(std::uintptr_t tok) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = slots_.find(tok);
        if (it == slots_.end()) return;
        if (it->second.active > 0) --it->second.active;
        if (it->second.active == 0 && it->second.erased) {
            slots_.erase(it);
            cv_.notify_all();
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::uintptr_t next_ = 1;
    std::unordered_map<std::uintptr_t, Slot> slots_;
};

// Shared state for one bounded event subscription (G339).
struct SubShared : std::enable_shared_from_this<SubShared> {
    std::uint64_t route_id = 0;
    std::uint64_t remote_rc_id = 0;  // non-zero for RC subscriptions on an acquired remote RC binding (IFC-0506)
    std::weak_ptr<RouteShared> route_weak;
    std::weak_ptr<RcSubHub> rc_hub_weak;  // set for Runtime Control subscriptions instead of `route_weak`
    std::atomic<std::uintptr_t> rc_event_token{0};  // [S1-C2] token passed to `rc->vtable->subscribe`
    std::shared_ptr<ReleaseSet> release_set;
    std::uint64_t release_entry_id = 0;
    Executor* handoff_exec = nullptr;
    InstanceCore* core = nullptr;
    Silence silence;
    std::size_t delivery_bound = kMaxSubscriptionDeliveries;
    std::atomic<logos_subscription_id_t> sub_id{0};
    std::atomic<bool> subscribed{false};     // `sub_id` is the subscription's, whatever its value (IF l.1395)
    std::atomic<bool> unsubscribed{false};   // the binding answered OK, under the handle's lock, or ended it
    std::atomic<bool> ended_at_binding{false};  // the binding reported its end (IF l.1478); before `unsubscribed`
    std::atomic<bool> unsubscribing{false};  // the author's `unsubscribe` runs
    std::atomic<bool> end_fired{false};

    EventCallback on_event;
    std::mutex end_mu;
    EndCallback on_end;

    std::mutex q_mu;
    std::condition_variable q_cv;
    std::deque<std::vector<std::uint8_t>> events;
    bool closed = false;
    bool stopped = false;  // closed by a release, its handle's or its own, and by no end
    bool passed = false;   // its delivery is over, with no heir so far
    bool overflowed = false;
    std::optional<ErrorCode> runtime_end;
    bool ending = false;  // its end was taken from the queue, to be told

    // [ROUTE-LEASE R6; G1412] A lease's subscription goes on in another part, on a new handle. That one (`heir`) gets
    // what this one had received and not delivered yet, once this one's running handler has returned, and delivers it
    // first. Until then it is `held`: it takes events and delivers none.
    // The bound counts what each part got itself, so a move alone ends nothing. All that waits, of whichever part,
    // stays within `kPartsAtBound` bounds: else a handler that does not return would hold more events with each move.
    std::deque<std::vector<std::uint8_t>> inherited;  // delivered before `events`
    std::size_t waits_before = 0;                     // while `held`: what the parts before this one hold
    static constexpr std::size_t kPartsAtBound = 2;
    bool held = false;
    std::shared_ptr<SubShared> heir;
    std::shared_ptr<SubShared> before;  // the part whose heir this one is, until it has passed on

    std::mutex worker_mu;
    std::condition_variable worker_cv;
    std::thread worker;  // shared mode; the first that stops it takes it
    // Kept after the worker has ended, unlike an executor's (`OwnThread`). A later thread can have this id only once
    // the worker is joined: then `stop` finds no thread to take, and only leaves out a wait with nothing to wait for.
    std::thread::id worker_tid;
    bool worker_joined = false;
    bool loop_over = false;
    std::atomic<bool> worker_finished{false};
    std::uint64_t join_entry_id = 0;             // the worker has ended its own subscription and is joined later
    std::shared_ptr<ModuleCallbacks> callbacks;  // confined mode

    logos_subscription_id_t id() const noexcept { return sub_id.load(std::memory_order_acquire); }

    // [SPEC INTERFACE l.1478, l.1482] (A429-SC-06) The binding ended it: `unsubscribe` would answer OK, so
    // nobody asks, and the route forgets the identifier under `subs_mu`. A later release or unsubscription never
    // names it again, so it cannot end a newer subscription that the binding gives the same identifier. Not under
    // the handle's lock: the binding may report the end during another operation on the handle.
    void ended_at_binding_now() noexcept {
        ended_at_binding.store(true, std::memory_order_release);
        unsubscribed.store(true, std::memory_order_release);
    }

    void fire_end_once(ErrorCode reason) noexcept {
        if (end_fired.exchange(true, std::memory_order_acq_rel)) return;
        EndCallback cb;
        {
            std::lock_guard<std::mutex> lock(end_mu);
            cb = std::move(on_end);
        }
        if (cb && !instance_failed(core) && !silenced(silence)) {
            const ActiveRouteHandlerGuard rg(route_id);
            const ActiveSubHandlerGuard sg(this);
            const ActiveRemoteRcCallbackGuard rrc(remote_rc_id);
            if (!catch_all([&] { cb(reason); })) {
                if (core != nullptr) core->mark_failed_and_report("subscription_end", /*deferred=*/true);
            }
        }
    }

    std::size_t waits_locked() const noexcept { return waits_before + inherited.size() + events.size(); }

    void push_event(std::vector<std::uint8_t> bytes) noexcept {
        bool wake = false;
        {
            std::lock_guard<std::mutex> lock(q_mu);
            if (closed || overflowed || runtime_end.has_value()) {
                wipe(bytes);
                return;
            }
            if (events.size() >= delivery_bound || waits_locked() >= kPartsAtBound * delivery_bound ||
                !catch_all([&] { events.push_back(std::move(bytes)); })) {
                wipe(bytes);
                overflowed = true;
            }
            wake = !held;  // else `adopt` does it
        }
        if (wake) schedule();
    }

    // [G339] An event past the delivery bound, and [IMPL] one there is no memory for or that has no bytes (an event
    // map is never empty): none is lost in silence (as the binding's, IF l.1472). Stops accepting, lets the
    // already-queued events drain, then unsubscribes and fires `on_end(ErrorCode::Module)`.
    void overflow() noexcept {
        bool wake = false;
        {
            std::lock_guard<std::mutex> lock(q_mu);
            if (closed || overflowed || runtime_end.has_value()) return;
            overflowed = true;
            wake = !held;
        }
        if (wake) schedule();
    }

    // Each item queued, an end included, has one wake of the worker or one post to the module thread.
    void schedule() noexcept {
        if (callbacks) {
            catch_all([&] { ModuleCallbacks::post(callbacks, [self = shared_from_this()] { self->deliver_next(); }); });
        } else {
            q_cv.notify_all();
        }
    }

    // False when it was stopped: nothing of it is told any more.
    bool signal_runtime_end(ErrorCode reason) noexcept {
        bool wake = false;
        {
            std::lock_guard<std::mutex> lock(q_mu);
            if (stopped) return false;
            if (!runtime_end.has_value()) runtime_end = reason;
            wake = !held;
        }
        if (wake) schedule();
        return true;
    }
    bool cut_off() noexcept;

    bool hand_over(const std::shared_ptr<SubShared>& next) noexcept;
    void pass_on() noexcept;
    void adopt(std::deque<std::vector<std::uint8_t>> rest, std::optional<ErrorCode> end, bool end_is_sdks) noexcept;

    // Something of it is still to be delivered or passed on: a lease does not release its handle yet.
    bool undelivered() noexcept {
        std::lock_guard<std::mutex> lock(q_mu);
        if (heir) return true;
        return !closed && !ending && (!inherited.empty() || !events.empty() || overflowed || runtime_end.has_value());
    }

    Result<void> unsubscribe() noexcept;
    void stop(bool second_waits = true) noexcept;
    void unsubscribe_and_stop(bool second_waits = true) noexcept;
    void end_by_sdk() noexcept;
    void end_undecodable() noexcept;

    bool start_delivery() noexcept {
        auto self = shared_from_this();
        if (core != nullptr && core->confined) {
            return catch_all([&] { callbacks = ModuleCallbacks::for_core(core); }) && callbacks != nullptr;
        }
        std::lock_guard<std::mutex> lock(worker_mu);
#if LOGOS_SDK_EXCEPTIONS
        try {
            worker = std::thread([self] { self->delivery_loop(); });
        } catch (...) {
            return false;
        }
#else
        worker = std::thread([self] { self->delivery_loop(); });
#endif
        worker_tid = worker.get_id();
        return true;
    }

    void delivery_loop() noexcept;
    // Delivers one event or the end; false when nothing is left to deliver.
    bool deliver_next() noexcept;
    void keep_worker_for_join(std::thread t) noexcept;

    static void event_trampoline(const char*, const std::uint8_t* cbor_data, std::size_t cbor_data_len,
                                 void* user_data) noexcept {
        auto* sub = static_cast<SubShared*>(user_data);
        if (sub == nullptr) return;
        if (cbor_data == nullptr || cbor_data_len == 0) return sub->overflow();
        std::vector<std::uint8_t> bytes;
        if (!catch_all([&] { bytes.assign(cbor_data, cbor_data + cbor_data_len); })) return sub->overflow();
        sub->push_event(std::move(bytes));
    }

    // [S1-C2] Token-indirected trampoline for Runtime Control subscriptions so a destroyed `SubShared`
    // after a failed `unsubscribe` or binding race never UAFs.
    static void rc_event_trampoline(const char*, const std::uint8_t* cbor_data, std::size_t cbor_data_len,
                                    void* user_data) noexcept {
        const auto tok = reinterpret_cast<std::uintptr_t>(user_data);
        const TokenRegistry<SubShared>::Scope scope(TokenRegistry<SubShared>::instance(), tok);
        if (!scope) return;
        SubShared* sub = scope.get();
        const ActiveRemoteRcCallbackGuard rrc(sub->remote_rc_id);
        if (cbor_data == nullptr || cbor_data_len == 0) return sub->overflow();
        std::vector<std::uint8_t> bytes;
        if (!catch_all([&] { bytes.assign(cbor_data, cbor_data + cbor_data_len); })) return sub->overflow();
        sub->push_event(std::move(bytes));
    }

    ~SubShared() { unregister_rc_token(); }

    void unregister_rc_token() noexcept {
        const std::uintptr_t tok = rc_event_token.exchange(0u, std::memory_order_acq_rel);
        if (tok != 0) TokenRegistry<SubShared>::instance().unregister(tok);
    }

    bool worker_done() const noexcept {
        if (callbacks) return callbacks->is_done();
        return worker_finished.load(std::memory_order_acquire);
    }

    void clear_callbacks_if_stopped() noexcept {
        bool safe = false;
        if (callbacks) {
            safe = callbacks->is_done();
        } else {
            std::lock_guard<std::mutex> lock(worker_mu);
            safe = worker_joined || loop_over;
        }
        if (!safe) return;
        EventCallback drop_ev = std::move(on_event);
        EndCallback drop_end;
        {
            std::lock_guard<std::mutex> lock(end_mu);
            drop_end = std::move(on_end);
        }
    }
};

struct SubReleaseEntry final : ReleaseEntry {
    std::shared_ptr<SubShared> sub;
    explicit SubReleaseEntry(std::shared_ptr<SubShared> s) noexcept : sub(std::move(s)) {}
    void release_now() noexcept override {
        if (sub) sub->unsubscribe_and_stop();
    }
};

// Shared state for one materialized `logos_route_handle_t`.
struct RouteShared : std::enable_shared_from_this<RouteShared> {
    std::uint64_t route_id = 0;
    std::uint64_t route_set_id = 0;
    std::uint64_t release_entry_id = 0;
    logos_route_handle_t handle{};
    std::shared_ptr<ReleaseSet> release_set;
    Executor* handoff_exec = nullptr;
    Executor* resume_exec = nullptr;
    InstanceCore* core = nullptr;
    Silence silence;

    // [SPEC INTERFACE l.1934-1935, G339] Held through each operation on the handle, its release and the
    // use of a response included, so the operations on one route are serialized; routes do not share it.
    // The handler check comes before it, and end callbacks never take it.
    std::mutex handle_mu;
    bool closing = false;  // the release has begun: no new call or subscription
    bool released = false;

    std::shared_ptr<ModuleCallbacks> callbacks;  // confined mode

    std::mutex end_mu;
    EndCallback on_end;
    SubEndCallback on_sub_end;
    std::optional<ErrorCode> ended_reason;
    bool end_fired = false;

    std::mutex subs_mu;
    std::unordered_map<logos_subscription_id_t, std::shared_ptr<SubShared>> subs_by_id;
    std::unordered_map<logos_subscription_id_t, ErrorCode> pending_sub_ends;
    // Each subscription's state, from before the binding has it until `handle.vtable->release` returns.
    std::vector<std::shared_ptr<SubShared>> kept_subs;
    const std::shared_ptr<OpenCalls> open_calls = std::make_shared<OpenCalls>();

    Executor* effective_resume_exec() noexcept {
        if (core != nullptr) return core->resume_executor_ensure_started();
        return resume_exec != nullptr ? resume_exec : handoff_exec;
    }

    Executor* effective_handoff_exec() noexcept {
        if (core != nullptr) return &core->service_thread;
        return handoff_exec;
    }

    // One operation on the handle, on this thread.
    class Operation {
    public:
        explicit Operation(RouteShared& r) : lock_(r.handle_mu), on_(r.route_id) {}

    private:
        std::lock_guard<std::mutex> lock_;
        OnHandleGuard on_;
    };

    // Asks the binding to end `sub`, unless it did already or the handle is gone: `asked` says which. A failure
    // changes nothing (IF l.1428): the route still knows the subscription, and the next one to come here asks again.
    Result<void> unsubscribe(SubShared& sub, bool& asked) noexcept {
        const Operation op(*this);
        asked = sub.subscribed.load(std::memory_order_acquire) && !sub.unsubscribed.load(std::memory_order_acquire) &&
                !released && handle.vtable != nullptr;
        if (!asked) return {};
        logos_result_t r{LOGOS_OK, nullptr, nullptr, 0};
        catch_all([&] { r = handle.vtable->unsubscribe(&handle, sub.id()); });
        auto status = abi_check::read_status(r);
        if (status) {
            sub.unsubscribed.store(true, std::memory_order_release);
            std::lock_guard<std::mutex> lock(subs_mu);
            subs_by_id.erase(sub.id());
        }
        return status;
    }

    void close_children_and_release_handle() noexcept {
        {
            const Operation op(*this);
            closing = true;
        }
        // 1. Release any prepared calls opened on this route.
        if (release_set) {
            for (std::uint64_t cid : open_calls->take()) release_set->release_one(cid);
        }

        // 2. Unsubscribe and stop all subscriptions on this route, also one that another thread is ending or that is
        //    over at the binding: its handler may still run (IF l.1434).
        std::vector<std::shared_ptr<SubShared>> subs;
        {
            std::lock_guard<std::mutex> lock(subs_mu);
            subs = kept_subs;
            subs_by_id.clear();
        }
        for (auto& sub : subs) {
            // One whose entry is gone: its release failed at the binding and is made again, or runs on another thread.
            if (!release_set || sub->release_entry_id == 0 || !release_set->release_one(sub->release_entry_id)) {
                sub->unsubscribe_and_stop();
            }
        }

        // 3. Release the route handle itself.
        {
            const Operation op(*this);
            if (released) return;
            released = true;
            if (handle.vtable != nullptr && handle.vtable->release != nullptr) {
                catch_all([&] { handle.vtable->release(&handle); });
            }
            handle = logos_route_handle_t{};
        }

        if (callbacks) callbacks->close();

        // 4. Now that `vtable->release` has returned, no more runtime callbacks can fire on this
        //    route, so subscription states and end callbacks can be safely dropped
        //    (breaking any reference cycle when a user callback captures a `Route` handle).
        std::vector<std::shared_ptr<SubShared>> drop_subs;
        {
            std::lock_guard<std::mutex> lock(subs_mu);
            drop_subs.swap(kept_subs);
        }
        EndCallback drop_end;
        SubEndCallback drop_sub_end;
        {
            std::lock_guard<std::mutex> lock(end_mu);
            drop_end = std::move(on_end);
            drop_sub_end = std::move(on_sub_end);
        }
    }

    static void route_end_trampoline(logos_error_code_t reason, void* user_data) noexcept {
        const GuardedScope guarded;
        auto* self = static_cast<RouteShared*>(user_data);
        if (self == nullptr) return;
        const OnHandleGuard on_runtime_thread(self->route_id);  // to the end of what the callback held
        const ErrorCode ec = (is_allocated(static_cast<int>(reason)) && reason != LOGOS_OK)
                                 ? from_c(reason)
                                 : ErrorCode::Module;
        EndCallback cb;
        {
            std::lock_guard<std::mutex> lock(self->end_mu);
            self->ended_reason = ec;
            if (!self->end_fired && self->on_end) {
                self->end_fired = true;
                cb = std::move(self->on_end);
            }
        }
        if (cb) {
            self->run_end_callback([self, cb = std::move(cb), ec] {
                if (instance_failed(self->core) || silenced(self->silence)) return;
                const OnHandleGuard on(self->route_id);
                const ActiveRouteHandlerGuard rg(self->route_id);
                if (!catch_all([&] { cb(ec); })) {
                    if (self->core != nullptr) self->core->mark_failed_and_report("route_end", /*deferred=*/true);
                }
            });
        }
    }

    // Here, or on the module thread of a confined instance. The route lives until its release returns,
    // which `callbacks` waits for.
    template <class F>
    void run_end_callback(F&& f) noexcept {
        if (callbacks) {
            ModuleCallbacks::post(callbacks, std::forward<F>(f));
        } else {
            f();
        }
    }

    static void sub_end_trampoline(logos_subscription_id_t sub_id, logos_error_code_t reason,
                                   void* user_data) noexcept {
        const GuardedScope guarded;
        auto* self = static_cast<RouteShared*>(user_data);
        if (self == nullptr) return;
        const OnHandleGuard on_runtime_thread(self->route_id);  // as above
        const ErrorCode ec = (is_allocated(static_cast<int>(reason)) && reason != LOGOS_OK)
                                 ? from_c(reason)
                                 : ErrorCode::Module;
        std::shared_ptr<SubShared> sub;
        {
            std::lock_guard<std::mutex> lock(self->subs_mu);
            auto it = self->subs_by_id.find(sub_id);
            if (it != self->subs_by_id.end()) {
                sub = it->second;
                sub->ended_at_binding_now();
                self->subs_by_id.erase(it);
            } else {
                self->pending_sub_ends.emplace(sub_id, ec);
            }
        }
        if (sub) sub->signal_runtime_end(ec);
        SubEndCallback cb;
        {
            std::lock_guard<std::mutex> lock(self->end_mu);
            cb = self->on_sub_end;
        }
        if (cb) {
            self->run_end_callback([self, cb = std::move(cb), ended = static_cast<const void*>(sub.get()), sub_id, ec] {
                if (instance_failed(self->core) || silenced(self->silence)) return;
                const ActiveRouteHandlerGuard rg(self->route_id);
                const ActiveSubHandlerGuard sg(ended);
                const OnHandleGuard on(self->route_id);
                if (!catch_all([&] { cb(sub_id, ec); })) {
                    if (self->core != nullptr) {
                        self->core->mark_failed_and_report("subscription_end", /*deferred=*/true);
                    }
                }
            });
        }
    }
};

struct RouteReleaseEntry final : ReleaseEntry {
    std::shared_ptr<RouteShared> route;
    explicit RouteReleaseEntry(std::shared_ptr<RouteShared> r) noexcept : route(std::move(r)) {}
    void release_now() noexcept override {
        if (route) route->close_children_and_release_handle();
    }
};

// [S1-C2, S1-C3] Shared per-Runtime-Control-binding subscription hub (INTERFACE l.1474-1484).
// Installs at most one `observe_subscription_end` registration per Runtime Control binding,
// serializes `subscribe`/`unsubscribe` under `op_mu` (lock order `op_mu -> subs_mu`; `subs_mu` is
// a leaf lock never held across vtable calls), and uses token-table indirection so late C callbacks
// never UAF.
struct RcSubHub final : RcSubHubBase, std::enable_shared_from_this<RcSubHub> {
    const logos_runtime_control_binding_t* rc = nullptr;
    Executor* handoff_exec = nullptr;
    InstanceCore* core = nullptr;
    std::weak_ptr<RemoteRcShared> remote_rc;
    std::uint64_t remote_rc_id = 0;
    bool is_remote = false;

    std::mutex op_mu;
    bool observer_installed = false;
    bool closed = false;
    std::uintptr_t hub_token = 0;

    std::mutex subs_mu;
    bool subscribing_in_flight = false;
    std::unordered_map<logos_subscription_id_t, std::shared_ptr<SubShared>> subs_by_id;
    std::unordered_map<logos_subscription_id_t, ErrorCode> pending_sub_ends;
    // [S1-C2] Subscriptions whose `rc->vtable->unsubscribe` failed (`INTERFACE l.1428`) are retried
    // in `close()` during `_MODULE_destroy` Step 4 (`INTERFACE l.1960`).
    std::vector<std::shared_ptr<SubShared>> retry_unsubs;

    RcSubHub(const logos_runtime_control_binding_t* binding, Executor* handoff, InstanceCore* c,
             std::weak_ptr<RemoteRcShared> remote = {}, std::uint64_t rrc_id = 0, bool remote_flag = false) noexcept
        : rc(binding),
          handoff_exec(handoff),
          core(c),
          remote_rc(std::move(remote)),
          remote_rc_id(rrc_id),
          is_remote(remote_flag) {}

    ~RcSubHub() override { close(); }

    Executor* effective_handoff_exec() const noexcept {
        if (core != nullptr) return &core->service_thread;
        return handoff_exec;
    }

    // Must be called under `op_mu`.
    Result<void> ensure_observer_locked() {
        if (observer_installed) return {};
        if (rc == nullptr) {
            return unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is unavailable"));
        }
        if (auto chk = abi_check::check_runtime_control(rc); !chk) return unexpected(std::move(chk).error());
        const std::uintptr_t tok = TokenRegistry<RcSubHub>::instance().register_object(shared_from_this());
        const logos_result_t r = rc->vtable->observe_subscription_end(
            rc, &RcSubHub::sub_end_trampoline, reinterpret_cast<void*>(tok));
        auto st = abi_check::read_status(r);
        if (!st) {
            TokenRegistry<RcSubHub>::instance().unregister(tok);
            return unexpected(std::move(st).error());
        }
        hub_token = tok;
        observer_installed = true;
        return {};
    }

    Result<void> unsubscribe(SubShared& sub, bool& asked) noexcept {
        std::lock_guard<std::mutex> op_lock(op_mu);
        asked = sub.subscribed.load(std::memory_order_acquire) && !sub.unsubscribed.load(std::memory_order_acquire) &&
                !closed && rc != nullptr && rc->vtable != nullptr;
        if (!asked) return {};
        const InstanceCore::BindingUse use(core);
        if (!use) {
            asked = false;
            return unexpected(use.refusal());
        }
        const RemoteBindingUse ruse(remote_rc, is_remote, /*allow_during_closing=*/true);
        if (!ruse) {
            asked = false;
            return unexpected(ruse.refusal());
        }
        logos_result_t r{LOGOS_OK, nullptr, nullptr, 0};
        catch_all([&] { r = rc->vtable->unsubscribe(rc, sub.id()); });
        auto status = abi_check::read_status(r);
        if (status) {
            sub.unsubscribed.store(true, std::memory_order_release);
            std::lock_guard<std::mutex> lock(subs_mu);
            subs_by_id.erase(sub.id());
        }
        return status;
    }

    void remember_failed_unsubscribe(const std::shared_ptr<SubShared>& sub) noexcept {
        if (!sub || !sub->subscribed.load(std::memory_order_acquire) ||
            sub->unsubscribed.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard<std::mutex> lock(subs_mu);
        subs_by_id.erase(sub->id());
        catch_all([&] {
            for (const auto& existing : retry_unsubs) {
                if (existing == sub) return;
            }
            retry_unsubs.push_back(sub);
        });
    }

    void close() noexcept override {
        std::uintptr_t tok = 0;
        std::vector<std::shared_ptr<SubShared>> retries;
        {
            std::lock_guard<std::mutex> op_lock(op_mu);
            if (closed) return;
            closed = true;
            tok = std::exchange(hub_token, 0u);
            {
                std::lock_guard<std::mutex> slock(subs_mu);
                retries.swap(retry_unsubs);
                subs_by_id.clear();
                pending_sub_ends.clear();
            }
            // Retry any subscriptions whose earlier `rc->vtable->unsubscribe` failed (`INTERFACE l.1960`).
            // [SPEC INTERFACE §2.5 l.1478; S1-R3] Never invoke `unsubscribe` on the end-observer trampoline thread.
            if (rc != nullptr && rc->vtable != nullptr && rc->vtable->unsubscribe != nullptr &&
                !TokenRegistry<RcSubHub>::instance().is_active_on_this_thread(tok)) {
                const RemoteBindingUse ruse(remote_rc, is_remote, /*allow_during_closing=*/true);
                if (ruse) {
                    for (auto& sub : retries) {
                        if (sub && sub->subscribed.load(std::memory_order_acquire) &&
                            !sub->unsubscribed.load(std::memory_order_acquire)) {
                            catch_all([&] { (void)rc->vtable->unsubscribe(rc, sub->id()); });
                            sub->unsubscribed.store(true, std::memory_order_release);
                        }
                    }
                }
            }
        }
        for (auto& sub : retries) {
            if (sub) sub->unregister_rc_token();
        }
        // Unregister outside `op_mu`; self-drain safe if called from inside `sub_end_trampoline`.
        if (tok != 0) TokenRegistry<RcSubHub>::instance().unregister(tok);
    }

    static void sub_end_trampoline(logos_subscription_id_t sub_id, logos_error_code_t reason,
                                   void* user_data) noexcept {
        const GuardedScope guarded;
        const auto tok = reinterpret_cast<std::uintptr_t>(user_data);
        const TokenRegistry<RcSubHub>::Scope scope(TokenRegistry<RcSubHub>::instance(), tok);
        if (!scope) return;
        RcSubHub* self = scope.get();
        const ActiveRemoteRcCallbackGuard rrc(self->remote_rc_id);
        // [SPEC INTERFACE l.1478] Nonzero reason required; map `LOGOS_OK` or unknown to `Module`.
        const ErrorCode ec = (is_allocated(static_cast<int>(reason)) && reason != LOGOS_OK)
                                 ? from_c(reason)
                                 : ErrorCode::Module;
        std::shared_ptr<SubShared> sub;
        {
            std::lock_guard<std::mutex> lock(self->subs_mu);
            auto it = self->subs_by_id.find(sub_id);
            if (it != self->subs_by_id.end()) {
                sub = it->second;
                sub->ended_at_binding_now();
                self->subs_by_id.erase(it);
            } else if (self->subscribing_in_flight) {
                // [S1-C3] Buffer only while `rc->vtable->subscribe` is actively in flight under `op_mu`,
                // so a late report for an already-unsubscribed ID never poisons a reused ID.
                catch_all([&] { self->pending_sub_ends.emplace(sub_id, ec); });
            }
        }
        if (sub) sub->signal_runtime_end(ec);
    }
};

// [ROUTE-LEASE R6; G1417] No event comes to it any more: its handle's end was reported [SPEC INTERFACE l.1435], or it
// was released.
inline bool SubShared::cut_off() noexcept {
    {
        std::lock_guard<std::mutex> lock(q_mu);
        if (stopped) return true;
    }
    const auto r = route_weak.lock();
    if (!r) return true;
    std::lock_guard<std::mutex> lock(r->end_mu);
    return r->ended_reason.has_value();
}

// The binding's answer. Nothing else is changed, and after an OK the next one gets that without asking.
inline Result<void> SubShared::unsubscribe() noexcept {
    if (!subscribed.load(std::memory_order_acquire) || unsubscribed.load(std::memory_order_acquire)) return {};
    bool asked = false;
    if (const auto r = route_weak.lock()) return r->unsubscribe(*this, asked);
    if (const auto h = rc_hub_weak.lock()) return h->unsubscribe(*this, asked);
    return {};
}

// [SPEC INTERFACE l.1416-1419, l.1434] No handler begins any more and the one that runs has returned, also for whoever
// comes second, if that one `second_waits`: a route's release always does, for it waits for the handlers itself. Not
// for a frame of this thread's own: nobody in the subscription's handler, nor its worker, waits here.
// [IMPL] Nor one that comes second and does not `second_waits`, when it reaches the worker before the release that came
// first: it leaves the worker to be joined later, as a frame of its own does, and that release waits for the end of
// the worker's loop. Joining it there waited for the handler, which may be waiting for this very thread (F18).
// Confined: `callbacks->close()` is all of that.
inline void SubShared::stop(bool second_waits) noexcept {
    const bool in_handler = is_in_sub_handler(this);
    std::shared_ptr<SubShared> earlier;
    {
        std::lock_guard<std::mutex> lock(q_mu);
        stopped = stopped || !closed;
        closed = true;
        if (!heir) {  // else they are the heir's
            for (auto& ev : events) wipe(ev);
            events.clear();
            for (auto& ev : inherited) wipe(ev);
            inherited.clear();
            earlier = before;
        }
    }
    // The handler that still runs may be of the part before this one, whose heir this is.
    const AtEnd stop_earlier([&]() noexcept {
        if (earlier) earlier->stop(second_waits);
    });
    if (callbacks) {
        callbacks->close();
        return;
    }
    q_cv.notify_all();
    std::unique_lock<std::mutex> lock(worker_mu);
    const bool own = in_handler || worker_tid == std::this_thread::get_id();
    std::thread taken = std::move(worker);
    if (!taken.joinable()) {
        // Another thread joins it, or it has ended its own subscription, or one that does not wait reached it first,
        // and its join may be queued behind this very thread (the service thread) or left to destroy's sweep: then the
        // end of its loop is enough.
        if (!own && second_waits) {
            worker_cv.wait(lock, [this] { return worker_joined || (join_entry_id != 0 && loop_over); });
        }
        return;
    }
    lock.unlock();
    if (own || !second_waits) {
        keep_worker_for_join(std::move(taken));
        return;
    }
    taken.join();
    lock.lock();
    worker_joined = true;
    worker_finished.store(true, std::memory_order_release);
    worker_cv.notify_all();
}

// [SPEC INTERFACE l.1961] A release: it ends the subscription whatever the binding answers.
inline void SubShared::unsubscribe_and_stop(bool second_waits) noexcept {
    const auto res = unsubscribe();
    stop(second_waits);
    if (const auto h = rc_hub_weak.lock()) {
        unregister_rc_token();
        if (!res && subscribed.load(std::memory_order_acquire) && !unsubscribed.load(std::memory_order_acquire)) {
            clear_callbacks_if_stopped();
            h->remember_failed_unsubscribe(shared_from_this());
        }
    }
}

// A worker whose subscription ended itself, or that a thread that does not wait left: joined on the service thread
// once its loop is over, or by destroy's sweep (IF l.1956-1958).
struct WorkerJoinEntry final : ReleaseEntry {
    std::thread worker;
    explicit WorkerJoinEntry(std::thread t) noexcept : worker(std::move(t)) {}
    WorkerJoinEntry(const WorkerJoinEntry&) = delete;
    WorkerJoinEntry& operator=(const WorkerJoinEntry&) = delete;
    ~WorkerJoinEntry() override { release_now(); }
    void release_now() noexcept override {
        if (!worker.joinable()) return;
        if (worker.get_id() == std::this_thread::get_id()) {
            worker.detach();  // the set itself was dropped by the worker: no instance is left to join it
        } else {
            worker.join();
        }
    }
};

inline void SubShared::keep_worker_for_join(std::thread t) noexcept {
    auto entry = std::make_shared<WorkerJoinEntry>(std::move(t));
    std::uint64_t over = 0;
    {
        std::lock_guard<std::mutex> lock(worker_mu);
        join_entry_id = release_set->insert(std::move(entry), kReleasePhaseSubscription);
        // A loop that ended before the entry was there posted no join: only a thread that does not wait meets that one.
        if (loop_over) over = join_entry_id;
        worker_cv.notify_all();
    }
    if (over == 0 || handoff_exec == nullptr) return;
    // Refused (teardown): the entry stays in the release set for destroy step 4.
    (void)handoff_exec->post(Closure([set = release_set, over] { set->release_one(over); }));
}

inline void SubShared::delivery_loop() noexcept {
    const GuardedScope guarded;
    const InOperation here;
    do {
        std::unique_lock<std::mutex> lock(q_mu);
        q_cv.wait(lock, [this] {
            // One that has an heir passes on only when it has what it inherits itself: the order stays.
            if (held) return closed && !heir;
            return !inherited.empty() || !events.empty() || closed || overflowed || runtime_end.has_value();
        });
    } while (deliver_next());
    pass_on();
    std::uint64_t join_id = 0;
    {
        std::lock_guard<std::mutex> lock(worker_mu);
        join_id = join_entry_id;
        loop_over = true;
        worker_finished.store(true, std::memory_order_release);
        worker_cv.notify_all();
    }
    if (join_id == 0 || handoff_exec == nullptr) return;
    // Refused (teardown): the entry stays in the release set for destroy step 4.
    (void)handoff_exec->post(Closure([set = release_set, join_id] { set->release_one(join_id); }));
}

// [G339] An end that the SDK makes: the subscription is over whatever the binding answers, and `on_end` says so, but
// not when the author's unsubscription or a release ended it first. Waits for a `subscribe` that has not given the
// identifier yet, and for an unsubscription in progress. (A429-SC-06) When the binding ended it, nobody asks the
// binding, and `on_end` still says so, once: before, the binding's OK did that.
inline void SubShared::end_by_sdk() noexcept {
    if (end_fired.load(std::memory_order_acquire)) return;
    bool asked = false;
    if (const auto r = route_weak.lock()) {
        (void)r->unsubscribe(*this, asked);
    } else if (const auto h = rc_hub_weak.lock()) {
        (void)h->unsubscribe(*this, asked);
    } else {
        return;
    }
    if (asked || ended_at_binding.load(std::memory_order_acquire)) fire_end_once(ErrorCode::Module);
}

// [G339, IMPL] The helper's last step of what the binding promises (IF l.1472): a typed event that does not decode
// ends the subscription. What waits behind it is dropped, not drained as by the bound: it came after the lost one.
inline void SubShared::end_undecodable() noexcept {
    {
        std::lock_guard<std::mutex> lock(q_mu);
        // Handed over meanwhile, while the handler ran: the heir tells it, and drops what waits. So does a later one,
        // when only the release of the handle has stopped this.
        if (heir || stopped) overflowed = true;
        if (closed && !heir) return;  // given up already
        closed = true;
        for (auto& ev : events) wipe(ev);
        events.clear();
        for (auto& ev : inherited) wipe(ev);
        inherited.clear();
        if (heir) return;
    }
    end_by_sdk();
}

// [ROUTE-LEASE R6; G1412] `next`, made `held` on another handle, goes on with this subscription. The binding was asked
// to end this one before. False when this one is over or tells its own end: then nothing goes on. One that the release
// of its handle stopped goes on. It never waits: a handler that runs passes the rest on when it has returned.
inline bool SubShared::hand_over(const std::shared_ptr<SubShared>& next) noexcept {
    {
        std::lock_guard<std::mutex> lock(next->q_mu);
        next->before = shared_from_this();
    }
    bool mine = false;
    bool now = false;
    std::size_t waits = 0;
    {
        std::lock_guard<std::mutex> lock(q_mu);
        if ((!closed || stopped) && !ending) {
            closed = true;
            heir = next;
            mine = true;
            now = passed;
            waits = waits_locked();  // no more come, and none is delivered before `next` has them
        }
    }
    {
        std::lock_guard<std::mutex> lock(next->q_mu);
        if (!mine) {
            next->before.reset();
            return false;
        }
        if (next->held) {  // else it has them already
            next->waits_before = waits;
            // What it got before this, past the limit: from the first one that is dropped on, all are, and it ends.
            while (!next->events.empty() && next->waits_locked() > kPartsAtBound * next->delivery_bound) {
                wipe(next->events.back());
                next->events.pop_back();
                next->overflowed = true;
            }
        }
    }
    if (callbacks) {
        callbacks->close();  // this is the module thread, so no handler runs but a frame of its own
        pass_on();
    } else if (now) {
        pass_on();
    } else {
        q_cv.notify_all();
    }
    return true;
}

// The rest of a part that has an heir: the last step of its delivery.
inline void SubShared::pass_on() noexcept {
    std::shared_ptr<SubShared> to;
    std::deque<std::vector<std::uint8_t>> rest;
    std::optional<ErrorCode> end;
    bool sdks = false;
    {
        std::lock_guard<std::mutex> lock(q_mu);
        passed = true;
        if (!heir) return;
        to = std::move(heir);
        heir.reset();
        rest = std::move(inherited);
        inherited.clear();
        if (!catch_all([&] {
                for (auto& ev : events) rest.push_back(std::move(ev));
            })) {
            overflowed = true;  // no memory for one: as past the bound
        }
        events.clear();
        sdks = overflowed;
        end = overflowed ? std::optional<ErrorCode>(ErrorCode::Module) : runtime_end;
    }
    to->adopt(std::move(rest), end, sdks);
}

// Takes what the part before had left, and begins to deliver. An `end` was that part's own: it ends this one as well,
// once the rest is delivered.
inline void SubShared::adopt(std::deque<std::vector<std::uint8_t>> rest, std::optional<ErrorCode> end,
                             bool end_is_sdks) noexcept {
    std::shared_ptr<SubShared> done;
    std::size_t items = 0;
    {
        std::lock_guard<std::mutex> lock(q_mu);
        done = std::move(before);
        before.reset();
        held = false;
        waits_before = 0;
        if (closed && !heir) {
            for (auto& ev : rest) wipe(ev);
        } else {
            inherited = std::move(rest);
            if (end.has_value()) {
                for (auto& ev : events) wipe(ev);
                events.clear();
                overflowed = end_is_sdks;
                if (!end_is_sdks) runtime_end = end;
            }
            items = inherited.size() + events.size() + (overflowed || runtime_end.has_value() ? 1u : 0u);
        }
    }
    if (!callbacks) {
        q_cv.notify_all();
        return;
    }
    for (std::size_t i = 0; i < items; ++i) schedule();
}

inline bool SubShared::deliver_next() noexcept {
    std::vector<std::uint8_t> ev;
    std::optional<ErrorCode> end_code;
    bool is_overflow = false;
    {
        std::lock_guard<std::mutex> lock(q_mu);
        if (heir) return false;
        if (!inherited.empty()) {
            ev = std::move(inherited.front());
            inherited.pop_front();
        } else if (!events.empty()) {
            ev = std::move(events.front());
            events.pop_front();
        } else if (overflowed) {
            end_code = ErrorCode::Module;
            is_overflow = true;
        } else if (runtime_end.has_value()) {
            end_code = *runtime_end;
        } else {
            return false;
        }
        ending = end_code.has_value();
    }
    if (!end_code.has_value()) {
        if (instance_failed(core) || silenced(silence)) {
            wipe(ev);
            return true;
        }
        EventDecoded decoded = EventDecoded::yes;
        {
            const ActiveRouteHandlerGuard rg(route_id);
            const ActiveSubHandlerGuard sg(this);
            const ActiveRemoteRcCallbackGuard rrc(remote_rc_id);
            if (!catch_all([&] { decoded = on_event(std::move(ev)); })) {
                if (core != nullptr) core->mark_failed_and_report("event_handler", /*deferred=*/true);
            }
        }
        if (decoded == EventDecoded::yes) return true;
        end_undecodable();
        return false;
    }
    if (is_overflow) {
        end_by_sdk();
    } else {
        fire_end_once(*end_code);
    }
    return false;
}

// Deterministic CBOR encoding/decoding helpers for Runtime Control route messages.
inline void write_schema_commitment(cbor::Writer& w, const std::array<std::uint8_t, 32>& root) {
    // Keys in deterministic CBOR order (length first, then lex):
    // "hash_suite" (10), "schema_root" (11), "hash_profile" (12), "commitment_model" (16).
    w.map(4);
    w.text("hash_suite");
    w.text(LOGOS_SCHEMA_COMMITMENT_HASH_SUITE_LITERAL);
    w.text("schema_root");
    w.bytes(root);
    w.text("hash_profile");
    w.text(LOGOS_SCHEMA_COMMITMENT_HASH_PROFILE_LITERAL);
    w.text("commitment_model");
    w.text(LOGOS_SCHEMA_COMMITMENT_COMMITMENT_MODEL_LITERAL);
}

inline void write_route_access(cbor::Writer& w, const RouteAccess& access) {
    std::uint64_t n = 0;
    if (access.methods.has_value()) ++n;
    if (access.publish_events.has_value()) ++n;
    if (access.subscribe_events.has_value()) ++n;
    w.map(n);
    // Keys: "methods" (7), "publish_events" (14), "subscribe_events" (16).
    if (access.methods.has_value()) {
        w.text("methods");
        w.array(access.methods->size());
        for (const auto& h : *access.methods) w.bytes(h);
    }
    if (access.publish_events.has_value()) {
        w.text("publish_events");
        w.array(access.publish_events->size());
        for (const auto& h : *access.publish_events) w.bytes(h);
    }
    if (access.subscribe_events.has_value()) {
        w.text("subscribe_events");
        w.array(access.subscribe_events->size());
        for (const auto& h : *access.subscribe_events) w.bytes(h);
    }
}

inline void write_provider_address(cbor::Writer& w, const RouteProviderAddress& addr) {
    // Keys: "provider" (8), "runtime_instance_id" (19).
    const std::uint64_t n = addr.runtime_instance_id.has_value() ? 2u : 1u;
    w.map(n);
    w.text("provider");
    w.text(addr.provider);
    if (addr.runtime_instance_id.has_value()) {
        w.text("runtime_instance_id");
        w.text(*addr.runtime_instance_id);
    }
}

inline std::vector<std::uint8_t> encode_establish_route_request(const RouteRequest& req) {
    std::vector<std::uint8_t> out;
    cbor::Writer w(out);
    // Keys: "access" (6), "contract" (8), "provider" (8, opt), "cardinality" (11), "request_key" (11).
    const std::uint64_t n = req.provider.has_value() ? 5u : 4u;
    w.map(n);
    w.text("access");
    write_route_access(w, req.access);
    w.text("contract");
    write_schema_commitment(w, req.contract_root);
    if (req.provider.has_value()) {
        w.text("provider");
        write_provider_address(w, *req.provider);
    }
    w.text("cardinality");
    w.text(req.cardinality == RouteCardinality::AllRuntimeVisible ? "all-runtime-visible" : "single");
    w.text("request_key");
    w.text(req.request_key);
    return out;
}

inline std::vector<std::uint8_t> encode_renew_route_request(std::string_view route_id,
                                                            std::string_view request_key) {
    std::vector<std::uint8_t> out;
    cbor::Writer w(out);
    // Keys: "route" (5), "request_key" (11).
    w.map(2);
    w.text("route");
    w.text(route_id);
    w.text("request_key");
    w.text(request_key);
    return out;
}

inline std::vector<std::uint8_t> encode_close_route_request(std::string_view route_id,
                                                            std::optional<std::string_view> reason) {
    std::vector<std::uint8_t> out;
    cbor::Writer w(out);
    // Keys: "route" (5), "reason" (6, opt).
    w.map(reason.has_value() ? 2u : 1u);
    w.text("route");
    w.text(route_id);
    if (reason.has_value()) {
        w.text("reason");
        w.text(*reason);
    }
    return out;
}

inline Result<RouteState> parse_route_state(const cbor::Value& v) {
    if (!v.is(cbor::Kind::Text) || !v.valid_utf8()) return unexpected(module_error("invalid route state"));
    const std::string_view s = v.text_view();
    if (s == "ready") return RouteState::Ready;
    if (s == "closed") return RouteState::Closed;
    if (s == "failed") return RouteState::Failed;
    if (s == "revoked") return RouteState::Revoked;
    if (s == "establishing") return RouteState::Establishing;
    return unexpected(module_error("unknown route state"));
}

inline Result<RouteRecordSummary> parse_route_record(const cbor::Value& v) {
    if (!v.is(cbor::Kind::Map)) return unexpected(module_error("route record is not a map"));
    const cbor::Value* rid = v.find("route");
    const cbor::Value* mod = v.find("module");
    const cbor::Value* st = v.find("state");
    if (rid == nullptr || !rid->is(cbor::Kind::Text) || !rid->valid_utf8() || mod == nullptr ||
        !mod->is(cbor::Kind::Text) || !mod->valid_utf8() || st == nullptr) {
        return unexpected(module_error("route record missing required fields"));
    }
    auto state = parse_route_state(*st);
    if (!state) return unexpected(std::move(state).error());
    RouteRecordSummary rec;
    rec.route_id.assign(rid->text_view());
    rec.module.assign(mod->text_view());
    rec.state = *state;
    if (const cbor::Value* exp = v.find("expires_at")) {
        if (!exp->is(cbor::Kind::Uint)) return unexpected(module_error("invalid expires_at"));
        rec.expires_at = exp->arg();
    }
    if (const cbor::Value* inv = v.find("invocation")) {
        if (!inv->is(cbor::Kind::Map)) return unexpected(module_error("invalid route invocation"));
        rec.has_invocation = true;
    }
    return rec;
}

// An `establish_route` answer: every route it opened, each ready.
struct EstablishedRoutes {
    bool partial = false;
    std::vector<RouteRecordSummary> records;
};

inline Result<EstablishedRoutes> parse_establish_response(std::span<const std::uint8_t> raw) {
    auto decoded = decode_payload(raw);
    if (!decoded || !decoded->is(cbor::Kind::Map)) {
        if (decoded) decoded->wipe_tree();
        return unexpected(module_error("establish_route response is not a valid CBOR map"));
    }
    const cbor::Value* partial_v = decoded->find("partial");
    const cbor::Value* routes_v = decoded->find("routes");
    const cbor::Value* cont_v = decoded->find("continuations");
    if (partial_v == nullptr || !partial_v->is(cbor::Kind::Bool) || routes_v == nullptr ||
        !routes_v->is(cbor::Kind::Array) || cont_v == nullptr || !cont_v->is(cbor::Kind::Array)) {
        decoded->wipe_tree();
        return unexpected(module_error("establish_route response missing required fields"));
    }
    if (!cont_v->items().empty()) {
        decoded->wipe_tree();
        return unexpected(module_error("establish_route returned continuations to a module's own binding"));
    }
    EstablishedRoutes out;
    out.partial = partial_v->arg() != 0;
    out.records.reserve(routes_v->items().size());
    for (const auto& item : routes_v->items()) {
        auto rec = parse_route_record(item);
        if (!rec) {
            decoded->wipe_tree();
            return unexpected(std::move(rec).error());
        }
        if (rec->state != RouteState::Ready) {
            std::string msg = "establish_route returned route " + rec->route_id + " in non-ready state";
            decoded->wipe_tree();
            return unexpected(module_error(std::move(msg)));
        }
        out.records.push_back(std::move(*rec));
    }
    decoded->wipe_tree();
    return out;
}

// [SPEC RUNTIME §9.3.2] `logos.runtime_control.renewal_session_outcome` is a closed CBOR map:
// - `{ outcome: "continued", revision: uint64, expires_at: uint64, valid_for_ms: uint64 }` (4 keys)
// - `{ outcome: "not-continued" }` (1 key)
// - `{ outcome: "unconfirmed" }` (1 key)
inline Result<RenewalSession> parse_renewal_session_outcome(const cbor::Value& v) {
    if (!v.is(cbor::Kind::Map)) return unexpected(module_error("invalid renewal session outcome"));
    const cbor::Value* ov = v.find("outcome");
    if (ov == nullptr || !ov->is(cbor::Kind::Text) || !ov->valid_utf8()) {
        return unexpected(module_error("invalid renewal session outcome"));
    }
    const std::string_view s = ov->text_view();
    if (s == "continued") {
        if (v.entries().size() != 4u) {
            return unexpected(module_error("invalid continued renewal session outcome"));
        }
        const cbor::Value* rev = v.find("revision");
        const cbor::Value* exp = v.find("expires_at");
        const cbor::Value* valid = v.find("valid_for_ms");
        if (rev == nullptr || !rev->is(cbor::Kind::Uint) || exp == nullptr || !exp->is(cbor::Kind::Uint) ||
            valid == nullptr || !valid->is(cbor::Kind::Uint)) {
            return unexpected(module_error("invalid continued renewal session fields"));
        }
        return RenewalSession{RenewalSessionOutcome::Continued, rev->arg(), exp->arg(), valid->arg()};
    }
    if (s == "not-continued") {
        if (v.entries().size() != 1u) {
            return unexpected(module_error("invalid not-continued renewal session outcome"));
        }
        return RenewalSession{RenewalSessionOutcome::NotContinued, 0u, 0u, 0u};
    }
    if (s == "unconfirmed") {
        if (v.entries().size() != 1u) {
            return unexpected(module_error("invalid unconfirmed renewal session outcome"));
        }
        return RenewalSession{RenewalSessionOutcome::Unconfirmed, 0u, 0u, 0u};
    }
    return unexpected(module_error("unknown renewal session outcome"));
}

inline Result<RouteRecordSummary> parse_renew_response(std::span<const std::uint8_t> raw) {
    auto decoded = decode_payload(raw);
    if (!decoded || !decoded->is(cbor::Kind::Map)) {
        if (decoded) decoded->wipe_tree();
        return unexpected(module_error("renew_route response is not a valid CBOR map"));
    }
    const cbor::Value* rv = decoded->find("route");
    if (rv == nullptr) {
        decoded->wipe_tree();
        return unexpected(module_error("renew_route response missing route"));
    }
    auto rec = parse_route_record(*rv);
    if (!rec) {
        decoded->wipe_tree();
        return unexpected(std::move(rec).error());
    }
    if (const cbor::Value* sv = decoded->find("session")) {
        auto sess = parse_renewal_session_outcome(*sv);
        if (!sess) {
            decoded->wipe_tree();
            return unexpected(std::move(sess).error());
        }
        rec->session = *sess;
    }
    decoded->wipe_tree();
    return rec;
}

inline Result<RouteState> parse_close_response(std::span<const std::uint8_t> raw) {
    auto decoded = decode_payload(raw);
    if (!decoded || !decoded->is(cbor::Kind::Map)) {
        if (decoded) decoded->wipe_tree();
        return unexpected(module_error("close_route response is not a valid CBOR map"));
    }
    const cbor::Value* sv = decoded->find("state");
    if (sv == nullptr) {
        decoded->wipe_tree();
        return unexpected(module_error("close_route response missing state"));
    }
    auto st = parse_route_state(*sv);
    decoded->wipe_tree();
    return st;
}

}  // namespace detail

namespace detail {
// [ROUTE-LEASE R6] A subscription that a lease carries to each new handle (`RouteLease::subscribe`), defined with the
// lease. The consumer holds one `Subscription` for it throughout.
struct CarriedSub;
struct LeaseShared;
inline logos_subscription_id_t carried_id(const CarriedSub& c) noexcept;
inline Result<void> carried_unsubscribe(CarriedSub& c) noexcept;
inline void carried_end(CarriedSub& c) noexcept;
}  // namespace detail

// --- Subscription (move-only RAII) ---------------------------------------------------------------

class Subscription {
public:
    Subscription() noexcept = default;
    explicit Subscription(std::shared_ptr<detail::SubShared> shared) noexcept : shared_(std::move(shared)) {}

    Subscription(const Subscription&) = delete;
    Subscription& operator=(const Subscription&) = delete;

    Subscription(Subscription&& o) noexcept {
        std::lock_guard<std::mutex> lock(o.mu_);
        shared_ = std::move(o.shared_);
        ended_ = std::move(o.ended_);
        carried_ = std::move(o.carried_);
        lease_ = std::move(o.lease_);
    }
    Subscription& operator=(Subscription&& o) noexcept {
        if (this != &o) {
            end();
            std::scoped_lock lock(mu_, o.mu_);
            shared_ = std::move(o.shared_);
            ended_ = std::move(o.ended_);
            carried_ = std::move(o.carried_);
            lease_ = std::move(o.lease_);
        }
        return *this;
    }

    // Ends the subscription whatever the binding answers; where `unsubscribe` is refused or made later, from the
    // service thread.
    ~Subscription() { end(); }

    // The binding's identifier; for one a lease carries, its part's on the current handle.
    logos_subscription_id_t id() const noexcept {
        if (const auto c = held_carried()) return detail::carried_id(*c);
        const auto s = held();
        return s ? s->id() : 0u;
    }
    explicit operator bool() const noexcept { return held() != nullptr || held_carried() != nullptr; }

    // After OK the handler hears nothing more, and this object is empty. A failure changes nothing: the subscription
    // is still the author's, events go on reaching the handler, and the next `unsubscribe` asks the binding again.
    // [IMPL] It is the SDK's promise to the author: the binding keeps that subscription too (IF l.1422, l.1428). One
    // at a time: another one while it runs, also on another thread, answers NOT_READY and changes nothing.
    // [SPEC INTERFACE l.1416-1419] OK comes after the handler that runs has returned, whoever else ends the
    // subscription meanwhile. So does a later OK of the empty object, after the handler ended its own subscription.
    // A thread that is in a handler or end callback of this route waits for none. [IMPL] In shared mode neither does
    // one that may be waited for (`detail::may_be_waited_for`) for an end that another thread began (F18, MODULE-KIT
    // §7); in confined mode it waits as the first one does.
    //
    // Inside an end callback or an operation of its own route the unsubscription is made later, on the
    // service thread (IF l.1468), and reports OK here. If it fails there, the handler hears nothing more all the same,
    // and the route's release asks the binding again.
    // [SPEC INTERFACE l.1937-1940] An event handler ends its own subscription only: for another one of its
    // route this answers NOT_READY and changes nothing.
    //
    // [ROUTE-LEASE R6] One that a lease carries (`RouteLease::subscribe`) ends its part on the current handle as above,
    // and is carried no more.
    Result<void> unsubscribe() noexcept {
        if (const auto c = held_carried()) {
            if (auto res = detail::carried_unsubscribe(*c); !res) return res;
            std::shared_ptr<void> lease;  // goes after the lock: perhaps the last hold of it
            std::lock_guard<std::mutex> lock(mu_);
            carried_.reset();
            lease = std::move(lease_);
            return {};
        }
        const auto s = held();
        if (!s) {
            wait_ended();
            return {};
        }
        const bool later = detail::is_on_handle(s->route_id);
        if (!later && in_handler_of_another(*s)) {
            return unexpected(
                Failure(ErrorCode::NotReady, "cannot end another subscription from inside route's own handler"));
        }
        if (s->unsubscribing.exchange(true, std::memory_order_acq_rel)) {
            return unexpected(Failure(ErrorCode::NotReady, "the subscription's unsubscription is in progress"));
        }
        const detail::AtEnd over([&]() noexcept { s->unsubscribing.store(false, std::memory_order_release); });
        if (!later || !hand_off(*s)) {
            if (auto res = s->unsubscribe(); !res) return res;
            release_entry(*s);
        }
        std::lock_guard<std::mutex> lock(mu_);
        ended_ = s;
        shared_.reset();
        return {};
    }

private:
    friend struct detail::LeaseShared;

    static Subscription carried_by_lease(std::shared_ptr<detail::CarriedSub> c, std::shared_ptr<void> lease) noexcept {
        Subscription s;
        s.carried_ = std::move(c);
        s.lease_ = std::move(lease);
        return s;
    }

    std::shared_ptr<detail::SubShared> held() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return shared_;
    }
    std::shared_ptr<detail::SubShared> take() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return std::move(shared_);
    }
    std::shared_ptr<detail::CarriedSub> held_carried() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return carried_;
    }
    std::shared_ptr<detail::CarriedSub> take_carried() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return std::move(carried_);
    }

    static bool in_handler_of_another(const detail::SubShared& s) noexcept {
        return detail::is_in_route_handler(s.route_id) && !detail::is_in_sub_handler(&s);
    }

    // The subscription is over for this object. The frame of the handler that ended it may still run, and an
    // unsubscription that was deferred may not be made yet.
    void wait_ended() noexcept {
        std::shared_ptr<detail::SubShared> s;
        {
            std::lock_guard<std::mutex> lock(mu_);
            s = ended_.lock();
        }
        if (!s || detail::is_on_handle(s->route_id) || in_handler_of_another(*s)) return;
        if (!release_in_set(*s)) s->stop(/*second_waits=*/!detail::may_be_waited_for());
    }

    // Through the release set, whose sweep waits for it. False: another release has it.
    static bool release_in_set(detail::SubShared& s) noexcept {
        return s.release_set && s.release_entry_id != 0 && s.release_set->release_one(s.release_entry_id);
    }
    static void release_entry(detail::SubShared& s) noexcept {
        if (!release_in_set(s)) s.unsubscribe_and_stop(/*second_waits=*/!detail::may_be_waited_for());
    }

    static bool hand_off(detail::SubShared& s) noexcept {
        if (!s.release_set || s.release_entry_id == 0) return false;
        Executor* ex = nullptr;
        if (auto route = s.route_weak.lock()) {
            ex = route->effective_handoff_exec();
        } else if (auto hub = s.rc_hub_weak.lock()) {
            ex = hub->effective_handoff_exec();
        } else {
            ex = s.handoff_exec;
        }
        if (ex == nullptr) return false;
        // Refused (teardown): the entry stays in the release set for destroy step 4.
        (void)ex->post(Closure([set = s.release_set, eid = s.release_entry_id] { set->release_one(eid); }));
        return true;
    }

    void end() noexcept {
        std::shared_ptr<void> lease;  // goes last: perhaps the last hold of it
        {
            std::lock_guard<std::mutex> lock(mu_);
            lease = std::move(lease_);
        }
        if (const auto c = take_carried()) return detail::carried_end(*c);
        const auto s = take();
        if (!s) return wait_ended();
        if ((detail::is_on_handle(s->route_id) || in_handler_of_another(*s)) && hand_off(*s)) return;
        release_entry(*s);
    }

    mutable std::mutex mu_;  // for the four below alone, so that two threads may call `unsubscribe`
    std::shared_ptr<detail::SubShared> shared_;
    std::weak_ptr<detail::SubShared> ended_;      // the one that `unsubscribe` answered OK for
    std::shared_ptr<detail::CarriedSub> carried_;  // instead of `shared_`: one that a lease carries
    std::shared_ptr<void> lease_;                 // with it, a hold of that lease (`detail::LeaseHold`)
};

// --- Route (copyable handle to one materialized route) -------------------------------------------

class Route {
public:
    Route() noexcept = default;
    explicit Route(std::shared_ptr<detail::RouteShared> shared) noexcept : shared_(std::move(shared)) {}

    static Result<Route> from_raw(logos_route_handle_t handle, std::shared_ptr<ReleaseSet> release_set,
                                  Executor* handoff_exec, Executor* resume_exec = nullptr,
                                  detail::InstanceCore* core = nullptr, EndCallback on_end = {},
                                  SubEndCallback on_sub_end = {}, std::uint64_t route_set_id = 0,
                                  detail::Silence silence = nullptr) {
        // [SPEC INTERFACE l.1960] Until the release set has the route, also when an allocation fails before.
        bool in_set = false;
        const detail::AtEnd release_handle([&]() noexcept {
            if (in_set || handle.vtable == nullptr || handle.vtable->release == nullptr) return;
            catch_all([&] { handle.vtable->release(&handle); });
        });
        if (auto chk = abi_check::check_route_handle(&handle); !chk) return unexpected(std::move(chk).error());
        if (!release_set) release_set = std::make_shared<ReleaseSet>();
        auto shared = std::make_shared<detail::RouteShared>();
        shared->route_id = release_set->alloc_id();
        shared->route_set_id = route_set_id;
        shared->release_entry_id = shared->route_id;
        shared->handle = handle;
        shared->release_set = release_set;
        shared->handoff_exec = handoff_exec;
        shared->resume_exec = resume_exec;
        shared->core = core;
        shared->silence = std::move(silence);
        shared->callbacks = detail::ModuleCallbacks::for_core(core);
        shared->on_end = std::move(on_end);
        shared->on_sub_end = std::move(on_sub_end);

        auto rel_entry = std::make_shared<detail::RouteReleaseEntry>(shared);
        rel_entry->within.route_set = route_set_id;
        release_set->insert_with_id(shared->release_entry_id, std::move(rel_entry), kReleasePhaseRoute);
        in_set = true;

        // Register route end and subscription end observers on the materialized route handle.
        logos_result_t oe{LOGOS_OK, nullptr, nullptr, 0};
        catch_all([&] {
            const detail::RouteShared::Operation op(*shared);
            oe = shared->handle.vtable->observe_end(&shared->handle, &detail::RouteShared::route_end_trampoline,
                                                    shared.get());
        });
        if (auto st = abi_check::read_status(oe); !st) {
            release_set->release_and_wait(shared->release_entry_id);
            return unexpected(std::move(st).error());
        }

        logos_result_t ose{LOGOS_OK, nullptr, nullptr, 0};
        catch_all([&] {
            const detail::RouteShared::Operation op(*shared);
            ose = shared->handle.vtable->observe_subscription_end(
                &shared->handle, &detail::RouteShared::sub_end_trampoline, shared.get());
        });
        if (auto st = abi_check::read_status(ose); !st) {
            release_set->release_and_wait(shared->release_entry_id);
            return unexpected(std::move(st).error());
        }

        return Route(std::move(shared));
    }

    explicit operator bool() const noexcept { return shared_ != nullptr; }
    std::uint64_t route_id() const noexcept { return shared_ ? shared_->route_id : 0u; }
    // The prepared calls on this route that are not released yet.
    std::size_t open_calls() const noexcept { return shared_ ? shared_->open_calls->size() : 0u; }
    // No prepared call is open on it, and none of its subscriptions has something left to deliver: its release cancels
    // and drops nothing.
    bool is_idle() const noexcept {
        if (!shared_) return true;
        if (open_calls() != 0) return false;
        std::lock_guard<std::mutex> lock(shared_->subs_mu);
        return std::none_of(shared_->kept_subs.begin(), shared_->kept_subs.end(),
                            [](const std::shared_ptr<detail::SubShared>& s) { return s->undelivered(); });
    }
    // The reason the route's end was reported with, once it was, with or without an end callback.
    std::optional<ErrorCode> end_reason() const noexcept {
        if (!shared_) return std::nullopt;
        std::lock_guard<std::mutex> lock(shared_->end_mu);
        return shared_->ended_reason;
    }

    void set_on_end(EndCallback on_end) const noexcept {
        if (!shared_) return;
        std::optional<ErrorCode> already;
        EndCallback fire_cb;
        {
            std::lock_guard<std::mutex> lock(shared_->end_mu);
            if (shared_->ended_reason.has_value() && !shared_->end_fired && on_end) {
                shared_->end_fired = true;
                already = shared_->ended_reason;
                fire_cb = std::move(on_end);
                shared_->on_end = {};
            } else if (!shared_->end_fired) {
                shared_->on_end = std::move(on_end);
            }
        }
        if (already.has_value() && fire_cb && !detail::instance_failed(shared_->core)) {
            if (!catch_all([&] { fire_cb(*already); })) {
                if (shared_->core != nullptr) shared_->core->mark_failed_and_report("route_end", /*deferred=*/true);
            }
        }
    }

    void set_on_subscription_end(SubEndCallback on_sub_end) const noexcept {
        if (!shared_) return;
        std::lock_guard<std::mutex> lock(shared_->end_mu);
        shared_->on_sub_end = std::move(on_sub_end);
    }

    // Explicitly releases the route handle (and any calls/subscriptions on it).
    // If called inside this route's own handler/end callback (IF l.1938-1940) or the completion of a call
    // on it (IF l.2043), defers release onto the service/handoff thread rather than deadlocking.
    void release() const noexcept {
        if (!shared_ || !shared_->release_set) return;
        const std::uint64_t eid = shared_->release_entry_id;
        if (detail::is_in_route_handler(shared_->route_id) || detail::is_in_completion_on(shared_->route_id)) {
            Executor* ex = shared_->effective_handoff_exec();
            if (ex != nullptr) {
                (void)ex->post(Closure([s = shared_->release_set, eid] { s->release_one(eid); }));
            }
            return;
        }
        shared_->release_set->release_and_wait(eid);
    }

    static Failure refused_on_this_thread() {
        return Failure::refused_here(OwnRefusal::Thread,
                                     "blocking call is forbidden on a confined or non-blocking thread");
    }

    // Blocking raw call on this route (refused on confined/non-blocking threads and inside own handler).
    Result<std::vector<std::uint8_t>> call_raw(std::string_view method, std::span<const std::uint8_t> params_cbor,
                                               bool sensitive_resp = false) const {
        if (!shared_) return unexpected(Failure(ErrorCode::NotReady, "route is empty"));
        if (is_non_blocking_thread()) {
            return unexpected(refused_on_this_thread());
        }
        if (detail::is_in_route_handler(shared_->route_id)) {
            return unexpected(
                Failure::refused_here(OwnRefusal::Handler, "cannot call route from inside its own handler"));
        }
        std::string m(method);
        const detail::RouteShared::Operation op(*shared_);
        if (shared_->closing || shared_->handle.vtable == nullptr) {
            return unexpected(Failure(ErrorCode::NotReady, "route already released"));
        }
        logos_route_handle_t& h = shared_->handle;
        std::uint8_t* out_ptr = nullptr;
        std::size_t out_len = 0;
        const logos_result_t r = h.vtable->call(&h, m.c_str(), params_cbor.data(), params_cbor.size(), &out_ptr, &out_len);
        // Also when the copy below throws.
        const detail::AtEnd release_buf([&]() noexcept {
            if (out_ptr != nullptr) {
                if (sensitive_resp && out_len > 0) secure_zero(out_ptr, out_len);
                catch_all([&] { h.vtable->release_response(&h, out_ptr, out_len); });
            }
        });
        auto st = abi_check::read_status(r);
        if (!st) return unexpected(std::move(st).error());
        if (out_ptr == nullptr || out_len == 0)
            return unexpected(module_error("route call returned empty OK response"));
        return std::vector<std::uint8_t>(out_ptr, out_ptr + out_len);
    }

    template <class Req, class Resp>
    Result<Resp> call_typed(std::string_view method, const Req& req, bool sensitive_req = false,
                            bool sensitive_resp = false) const {
        auto enc = encode_checked_request(req, sensitive_req);
        if (!enc) return unexpected(std::move(enc).error());
        const WipeAtEnd wipe_enc(*enc, sensitive_req);
        auto raw = call_raw(method, *enc, sensitive_resp);
        if (!raw) return unexpected(std::move(raw).error());
        const WipeAtEnd wipe_raw(*raw, sensitive_resp);
        return decode_checked_response<Resp>(*raw, sensitive_resp);
    }

    // Prepares an asynchronous raw call on this route (does NOT submit yet).
    Result<PreparedCall> prepare_raw(std::string_view method, std::span<const std::uint8_t> params_cbor,
                                     std::optional<std::uint64_t> timeout_ms, CompletionCallback on_done,
                                     bool sensitive_resp = false) const {
        if (!shared_) return unexpected(Failure(ErrorCode::NotReady, "route is empty"));
        if (detail::is_in_route_handler(shared_->route_id)) {
            return unexpected(
                Failure::refused_here(OwnRefusal::Handler, "cannot prepare call from inside route's own handler"));
        }
        if (on_done.unallocated()) return unexpected(module_error("out of memory for the completion callback"));
        const std::uint64_t call_id = shared_->release_set->alloc_id();
        auto box = std::make_shared<detail::ConsumerCallBox>();
        box->call_id = call_id;
        box->route_id = shared_->route_id;
        box->open = shared_->open_calls;
        box->on_done = std::move(on_done);
        box->core = shared_->core;
        box->silence = shared_->silence;
        box->callbacks = detail::ModuleCallbacks::for_core(shared_->core);
        box->sensitive = sensitive_resp;

        auto entry = std::make_shared<PreparedCallEntry>();
        entry->keepalive = box;
        entry->within = {shared_->route_id, shared_->route_set_id};

        logos_async_options_t opts{};
        opts.abi_version = kAsyncCallAbiVersion;
        opts.struct_size = sizeof(opts);
        opts.has_timeout = timeout_ms.has_value();
        opts.timeout_ms = timeout_ms.value_or(0u);

        logos_async_callbacks_t cbs{};
        cbs.abi_version = kAsyncCallAbiVersion;
        cbs.struct_size = sizeof(cbs);
        cbs.complete = &detail::ConsumerCallBox::on_complete;
        cbs.user_data = box.get();

        const std::string m(method);
        Result<void> st = unexpected(Failure(ErrorCode::NotReady, "route already released"));
        {
            PreparedCallEntry::Preparing preparing(*entry);
            shared_->release_set->insert_with_id(call_id, entry, kReleasePhaseCall);
            {
                const detail::RouteShared::Operation op(*shared_);
                if (!shared_->closing && shared_->handle.vtable != nullptr) {
                    logos_route_handle_t& h = shared_->handle;
                    shared_->open_calls->add(call_id);  // under the lock, so the route's release finds it (IF l.2005)
                    st = abi_check::read_status(h.vtable->prepare_call(&h, m.c_str(), params_cbor.data(),
                                                                       params_cbor.size(), &opts, &cbs, &entry->call));
                }
            }
            if (st) st = abi_check::check_async_call(&entry->call);
            if (st) preparing.prepared();
        }
        if (!st) {
            shared_->release_set->release_and_wait(call_id);
            return unexpected(std::move(st).error());
        }
        return PreparedCall(shared_->release_set, shared_->effective_handoff_exec(), call_id, std::move(entry));
    }

    template <class Req, class Resp, class OnDone>
    Result<PreparedCall> prepare_typed(std::string_view method, const Req& req,
                                       std::optional<std::uint64_t> timeout_ms, OnDone&& on_done,
                                       bool sensitive_req = false, bool sensitive_resp = false) const {
        auto enc = encode_checked_request(req, sensitive_req);
        if (!enc) return unexpected(std::move(enc).error());
        const WipeAtEnd wipe_enc(*enc, sensitive_req);
        using Fn = std::decay_t<OnDone>;
        Fn fn(std::forward<OnDone>(on_done));
        CompletionCallback cb([fn = std::move(fn), sensitive_resp](Result<std::vector<std::uint8_t>> raw) mutable {
            if (!raw) {
                fn(unexpected(std::move(raw).error()));
                return;
            }
            const WipeAtEnd wipe_raw(*raw, sensitive_resp);
            auto resp = decode_checked_response<Resp>(*raw, sensitive_resp);
            const WipeAtEnd wipe_resp(resp, sensitive_resp);  // `on_done` copies what it keeps (G339)
            fn(std::move(resp));
        });
        return prepare_raw(method, *enc, timeout_ms, std::move(cb), sensitive_resp);
    }

    // Submits a typed async call and returns a C++20 coroutine awaitable (`AsyncCall<Resp>`).
    // Resumes the awaiting coroutine ONLY via posted resume on module/service thread (Fable C1).
    template <class Req, class Resp>
    AsyncCall<Resp> call_async_typed(std::string_view method, const Req& req,
                                     std::optional<std::uint64_t> timeout_ms = std::nullopt,
                                     bool sensitive_req = false, bool sensitive_resp = false) const {
        if (!shared_) return AsyncCall<Resp>(unexpected(Failure(ErrorCode::NotReady, "route is empty")));
        Executor* resume_ex = shared_->effective_resume_exec();
        if (resume_ex == nullptr) {
            return AsyncCall<Resp>(unexpected(Failure(ErrorCode::NotReady, "resume executor unavailable")));
        }
        auto enc = encode_checked_request(req, sensitive_req);
        if (!enc) return AsyncCall<Resp>(unexpected(std::move(enc).error()));
        const WipeAtEnd wipe_enc(*enc, sensitive_req);
        auto cell = std::make_shared<CompletionCell<detail::RawCallOutcome>>(*resume_ex);
        CompletionCallback cb(detail::AnswersWaiter{},
                              [cell, sensitive_resp](Result<std::vector<std::uint8_t>> raw) mutable {
                                  (void)cell->complete(detail::RawCallOutcome(std::move(raw), sensitive_resp));
                              });
        auto prepared = prepare_raw(method, *enc, timeout_ms, std::move(cb), sensitive_resp);
        if (!prepared) return AsyncCall<Resp>(unexpected(std::move(prepared).error()));
        if (auto sub_res = prepared->submit(); !sub_res) {
            prepared->release();
            return AsyncCall<Resp>(unexpected(std::move(sub_res).error()));
        }
        return AsyncCall<Resp>(std::move(*prepared), std::move(cell));
    }

    // Subscribes to raw CBOR events on this route with a custom delivery bound (default 1024, G339).
    Result<Subscription> subscribe_raw_bounded(std::string_view event_name, std::size_t delivery_bound,
                                               EventCallback on_event, EndCallback on_end = {}) const {
        return subscribe_part(event_name, delivery_bound, std::move(on_event), std::move(on_end), /*held=*/false);
    }

    // `held`: it takes events, and delivers none before `SubShared::adopt` (ROUTE-LEASE R6).
    Result<Subscription> subscribe_part(std::string_view event_name, std::size_t delivery_bound,
                                        EventCallback on_event, EndCallback on_end, bool held) const {
        if (!shared_) return unexpected(Failure(ErrorCode::NotReady, "route is empty"));
        if (detail::is_in_route_handler(shared_->route_id)) {
            return unexpected(
                Failure::refused_here(OwnRefusal::Handler, "cannot subscribe from inside route's own handler"));
        }
        if (on_event.unallocated()) return unexpected(module_error("out of memory for the event callback"));
        if (delivery_bound == 0) delivery_bound = 1;
        auto sub = std::make_shared<detail::SubShared>();
        sub->route_id = shared_->route_id;
        sub->route_weak = shared_;
        sub->release_set = shared_->release_set;
        sub->core = shared_->core;
        sub->silence = shared_->silence;
        sub->held = held;
        sub->handoff_exec = shared_->effective_handoff_exec();
        sub->delivery_bound = delivery_bound;
        sub->on_event = std::move(on_event);
        sub->on_end = std::move(on_end);

        if (!sub->start_delivery()) {
            return unexpected(module_error("failed to start subscription delivery thread"));
        }
        // [SPEC INTERFACE l.1957] Unless it is given to the caller, also when an allocation fails: it is ended at the
        // binding, and its worker is joined.
        bool given = false;
        const detail::AtEnd stop([&]() noexcept {
            if (given) return;
            if (sub->release_entry_id == 0 || !sub->release_set->release_one(sub->release_entry_id)) {
                sub->unsubscribe_and_stop();
            }
        });

        std::string ev(event_name);
        logos_subscription_id_t sid = 0;
        Result<void> st = unexpected(Failure(ErrorCode::NotReady, "route already released"));
        std::optional<ErrorCode> early_end;
        {
            const detail::RouteShared::Operation op(*shared_);
            if (!shared_->closing && shared_->handle.vtable != nullptr) {
                {
                    // An end kept from before this call is of no subscription that can still begin.
                    std::lock_guard<std::mutex> lock(shared_->subs_mu);
                    shared_->pending_sub_ends.clear();
                    shared_->kept_subs.push_back(sub);
                }
                logos_route_handle_t& h = shared_->handle;
                st = abi_check::read_status(
                    h.vtable->subscribe(&h, ev.c_str(), &detail::SubShared::event_trampoline, sub.get(), &sid));
            }
            if (st) {
                // Under the lock, so the route's release finds the subscription.
                sub->sub_id.store(sid, std::memory_order_release);
                sub->subscribed.store(true, std::memory_order_release);
                sub->release_entry_id = shared_->release_set->alloc_id();
                shared_->release_set->insert_with_id(sub->release_entry_id,
                                                     std::make_shared<detail::SubReleaseEntry>(sub),
                                                     kReleasePhaseSubscription);
                std::lock_guard<std::mutex> lock(shared_->subs_mu);
                auto pit = shared_->pending_sub_ends.find(sid);
                if (pit != shared_->pending_sub_ends.end()) {
                    early_end = pit->second;
                    shared_->pending_sub_ends.erase(pit);
                    sub->ended_at_binding_now();  // (A429-SC-06) as in the end trampoline
                } else {
                    shared_->subs_by_id.emplace(sid, sub);
                }
            } else {
                std::lock_guard<std::mutex> lock(shared_->subs_mu);
                std::erase(shared_->kept_subs, sub);
            }
        }
        if (!st) return unexpected(std::move(st).error());
        if (early_end.has_value()) sub->signal_runtime_end(*early_end);
        given = true;
        return Subscription(std::move(sub));
    }

    Result<Subscription> subscribe_raw(std::string_view event_name, EventCallback on_event,
                                       EndCallback on_end = {}) const {
        return subscribe_raw_bounded(event_name, kMaxSubscriptionDeliveries, std::move(on_event), std::move(on_end));
    }

    template <class Ev, class OnEvent>
    Result<Subscription> subscribe(std::string_view event_name, OnEvent&& on_event, EndCallback on_end = {},
                                   bool sensitive = false,
                                   std::size_t delivery_bound = kMaxSubscriptionDeliveries) const {
        return subscribe_raw_bounded(event_name, delivery_bound,
                                     typed_handler<Ev>(event_name, std::forward<OnEvent>(on_event), sensitive),
                                     std::move(on_end));
    }

    // The handler of raw events that decodes each as an `Ev` for `on_event`. One that does not decode ends the
    // subscription.
    template <class Ev, class OnEvent>
    static EventCallback typed_handler(std::string_view event_name, OnEvent&& on_event, bool sensitive) {
        using Fn = std::decay_t<OnEvent>;
        Fn fn(std::forward<OnEvent>(on_event));
        return EventCallback([fn = std::move(fn), name = std::string(event_name),
                              sensitive](std::vector<std::uint8_t> bytes) mutable {
            Result<Ev> ev = unexpected(Failure(ErrorCode::Module));
            catch_all([&] { ev = decode_checked_event<Ev>(bytes, sensitive); });  // no memory for it is no exception of `fn`
            if (sensitive) wipe(bytes);
            if (!ev) {
                detail::note_undecodable_event(name);
                return detail::EventDecoded::no;
            }
            const WipeAtEnd wipe_ev(*ev, sensitive);
            fn(*ev);
            return detail::EventDecoded::yes;
        });
    }

private:
    std::shared_ptr<detail::RouteShared> shared_;
};

struct OpenedRoute {
    RouteRecordSummary record;
    Result<Route> route;
};

struct OpenedRoutes {
    std::vector<OpenedRoute> routes;
    bool partial = false;
};

namespace detail {

struct RouteForgetter {
    virtual ~RouteForgetter() = default;
    virtual void forget_route(std::uint64_t route_id) noexcept = 0;
};

// [S1-C1] Move-only RAII guard for materialized `OpenedRoutes` in transit inside a `CompletionCell`
// or `ModuleCallbacks::post` closure. Disarmed on delivery to `await_resume()` / user `on_done`;
// if destroyed unconsumed (un-awaited `open_route_async` or closed `ModuleThread`, G440), releases
// every materialized `Route` and forgets it from `RouteSet` immediately.
struct UnconsumedRoutes {
    Result<OpenedRoutes> result = unexpected(Failure(ErrorCode::Cancelled, "async call released without a completion"));
    std::weak_ptr<RouteForgetter> owner;
    bool armed = true;

    UnconsumedRoutes() noexcept = default;
    UnconsumedRoutes(Result<OpenedRoutes> res, std::weak_ptr<RouteForgetter> own) noexcept
        : result(std::move(res)), owner(std::move(own)), armed(true) {}
    UnconsumedRoutes(const UnconsumedRoutes&) = delete;
    UnconsumedRoutes& operator=(const UnconsumedRoutes&) = delete;
    UnconsumedRoutes(UnconsumedRoutes&& o) noexcept
        : result(std::move(o.result)), owner(std::move(o.owner)), armed(std::exchange(o.armed, false)) {}
    UnconsumedRoutes& operator=(UnconsumedRoutes&& o) noexcept {
        if (this != &o) {
            release_if_armed();
            result = std::move(o.result);
            owner = std::move(o.owner);
            armed = std::exchange(o.armed, false);
        }
        return *this;
    }
    ~UnconsumedRoutes() { release_if_armed(); }

    Result<OpenedRoutes> take() noexcept {
        armed = false;
        return std::move(result);
    }

    void release_if_armed() noexcept {
        if (!armed) return;
        armed = false;
        if (!result) return;
        const auto own = owner.lock();
        for (auto& item : result->routes) {
            if (item.route && *item.route) {
                const std::uint64_t rid = item.route->route_id();
                item.route->release();
                if (own) own->forget_route(rid);
            }
        }
        result->routes.clear();
    }
};

}  // namespace detail

// [S1-C1] Specialization for `open_route_async`: transports materialized routes through
// `detail::UnconsumedRoutes` so an un-awaited or abandoned call releases them immediately.
template <>
class AsyncCall<OpenedRoutes> {
public:
    explicit AsyncCall(Result<OpenedRoutes> immediate) noexcept : immediate_(std::move(immediate)) {}

    AsyncCall(PreparedCall call, std::shared_ptr<CompletionCell<detail::UnconsumedRoutes>> cell) noexcept
        : call_(std::move(call)), cell_(std::move(cell)) {}

    AsyncCall(const AsyncCall&) = delete;
    AsyncCall& operator=(const AsyncCall&) = delete;
    AsyncCall(AsyncCall&& o) noexcept
        : call_(std::move(o.call_)), cell_(std::move(o.cell_)), immediate_(std::move(o.immediate_)) {}
    AsyncCall& operator=(AsyncCall&& o) noexcept {
        if (this != &o) {
            drop();
            call_ = std::move(o.call_);
            cell_ = std::move(o.cell_);
            immediate_ = std::move(o.immediate_);
        }
        return *this;
    }
    ~AsyncCall() { drop(); }

    void cancel() noexcept {
        if (call_.has_value()) call_->cancel();
    }

    void cancel_and_release() noexcept {
        if (call_.has_value()) {
            call_->cancel();
            call_->release();
            call_.reset();
        }
        if (cell_ && !cell_->awaited()) cell_.reset();
    }

    struct Awaiter {
        AsyncCall* self;
        std::optional<CompletionCell<detail::UnconsumedRoutes>::Awaiter> inner;

        explicit Awaiter(AsyncCall* s) noexcept : self(s) {
            if (!self->immediate_.has_value() && self->cell_) inner.emplace(self->cell_->operator co_await());
        }

        bool await_ready() const noexcept {
            return self->immediate_.has_value() || !inner.has_value() || inner->await_ready();
        }

        bool await_suspend(std::coroutine_handle<> h) noexcept {
            if (!inner.has_value()) return false;
            return inner->await_suspend(h);
        }

        Result<OpenedRoutes> await_resume() {
            if (self->call_.has_value()) {
                self->call_->release();
                self->call_.reset();
            }
            if (self->immediate_.has_value()) {
                Result<OpenedRoutes> out = std::move(*self->immediate_);
                self->immediate_.reset();
                return out;
            }
            if (!inner.has_value()) {
                return unexpected(Failure(ErrorCode::Module, "AsyncCall has no completion cell"));
            }
            detail::UnconsumedRoutes u = inner->await_resume();
            inner.reset();
            self->cell_.reset();
            return u.take();
        }
    };

    Awaiter operator co_await() & noexcept { return Awaiter{this}; }
    Awaiter operator co_await() && noexcept { return Awaiter{this}; }

private:
    void drop() noexcept {
        if (cell_) cell_->abandon();
        cancel_and_release();
        cell_.reset();
        if (immediate_.has_value() && immediate_->has_value()) {
            for (auto& item : (*immediate_)->routes) {
                if (item.route && *item.route) item.route->release();
            }
            immediate_.reset();
        }
    }

    std::optional<PreparedCall> call_;
    std::shared_ptr<CompletionCell<detail::UnconsumedRoutes>> cell_;
    std::optional<Result<OpenedRoutes>> immediate_;
};

// --- Route leases: what a lease is made with (logos-sdk-common docs/ROUTE-LEASE.md) ----------------

// [ROUTE-LEASE R7; SPEC INTERFACE l.3331-3334; RUNTIME l.1271-1272, l.1279] Whether a call that failed with `code`
// may run again because it never reached the provider. Provider code completes only with OK, METHOD_NOT_FOUND,
// INVALID_PARAMS, MODULE or CANCELLED, and any other status of it becomes MODULE; NOT_AUTHORISED and NOT_READY come
// from the boundary that decides whether to admit a new operation. TRANSPORT_ERROR "does not prove that the provider
// did not execute the call" (RUNTIME l.1281-1282): never, nor TIMEOUT, CANCELLED, MODULE or a contract error.
inline constexpr bool retry_is_safe(ErrorCode code) noexcept {
    return code == ErrorCode::NotAuthorised || code == ErrorCode::NotReady;
}
// The same for a failure, whose cause this SDK knows: a call refused because its thread may not block is refused there
// on every handle.
inline bool retry_is_safe(const Failure& failure) noexcept {
    return failure.own_refusal != OwnRefusal::Thread && retry_is_safe(failure.code);
}

// [ROUTE-LEASE R5; IMPL] Replaced handles that have not ended, kept for whoever still holds one; past so many, the
// oldest without an open call is released.
inline constexpr std::size_t kLeaseRetiredKept = 4;
// [ROUTE-LEASE R6; G1417, IMPL] The pause before refused resubscriptions are tried again, doubled for each try that
// left one refused, up to the second figure. A subscription that can deliver no more ends at so many refusals in a
// row, and so long after the first of them.
inline constexpr std::uint64_t kLeaseCarryPauseMs = 1000;
inline constexpr std::uint64_t kLeaseCarryPauseMaxMs = 30'000;
inline constexpr int kLeaseCarryRefusals = 5;
inline constexpr std::uint64_t kLeaseCarryEndMs = 15'000;
// [ROUTE-LEASE R11; IMPL] How long `connect_remote` waits for releases of remote bindings in the background.
inline constexpr std::chrono::milliseconds kRemoteReleaseWait{5000};

namespace detail {

// A copyable callable that its copies share, as `EndCallback`.
template <class Sig>
class SharedCallback;

template <class R, class... Args>
class SharedCallback<R(Args...)> {
public:
    SharedCallback() noexcept = default;
    SharedCallback(std::nullptr_t) noexcept {}

    template <class F>
        requires(!std::is_same_v<std::decay_t<F>, SharedCallback> &&
                 !std::is_same_v<std::decay_t<F>, std::nullptr_t> &&
                 std::is_invocable_r_v<R, std::decay_t<F>&, Args...>)
    SharedCallback(F&& f) : box_(std::make_shared<Model<std::decay_t<F>>>(std::forward<F>(f))) {}

    explicit operator bool() const noexcept { return box_ != nullptr; }
    R operator()(Args... args) const { return box_->call(std::forward<Args>(args)...); }

private:
    struct Concept {
        virtual ~Concept() = default;
        virtual R call(Args... args) = 0;
    };
    template <class Fn>
    struct Model final : Concept {
        Fn fn;
        template <class U>
        explicit Model(U&& u) : fn(std::forward<U>(u)) {}
        R call(Args... args) override { return static_cast<R>(fn(std::forward<Args>(args)...)); }
    };
    std::shared_ptr<Concept> box_;
};

}  // namespace detail

// [ROUTE-LEASE R3] The wall clock that a lease compares `expires_at` with at each use, as whole milliseconds since
// 1970-01-01T00:00:00Z [SPEC RUNTIME l.3165]. Empty: `system_wall_clock_ms`. A test gives its stand-in's.
using WallClock = detail::SharedCallback<std::uint64_t()>;

// [ROUTE-LEASE R3; G1401] Milliseconds of a clock that nobody sets, since any fixed moment. Empty: `system_monotonic_ms`,
// or the wall clock when one is given, so that a test need give one clock only.
using MonotonicClock = detail::SharedCallback<std::uint64_t()>;

inline std::uint64_t system_monotonic_ms() noexcept {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    return ms > 0 ? static_cast<std::uint64_t>(ms) : 0u;
}

inline std::uint64_t system_wall_clock_ms() noexcept {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
    return ms > 0 ? static_cast<std::uint64_t>(ms) : 0u;
}

// [ROUTE-LEASE R6] What the replacement hook is given: the handle replaced, which stays valid until its own end
// [SPEC RUNTIME l.744, l.3600], and the new one.
struct LeaseReplacement {
    Route old_route;
    Route new_route;
    bool reopened = false;  // a new route (R4), not the old one renewed
};

using LeaseReplacedCallback = detail::SharedCallback<void(const LeaseReplacement&)>;
using LeaseRouteCallback = detail::SharedCallback<void(Result<Route>)>;
using LeaseDoneCallback = detail::SharedCallback<void(Result<void>)>;
// Called once, when something that ends in the background has ended.
using DoneCallback = detail::SharedCallback<void()>;

// Each may stay empty. The two clocks may be called on any thread, until the lease or its route set is closed; they use
// nothing of the lease, and close neither. The two callbacks are the module's code, and run where `RouteLease` says
// (R12).
struct LeaseOptions {
    WallClock clock{};                    // R3; empty: the system's
    LeaseReplacedCallback on_replaced{};  // R6
    MonotonicClock monotonic{};           // R3; empty: follows `clock`, else the system's
    // [ROUTE-LEASE R11; G1410] The lease ended with its remote Runtime Control binding, once: with `NOT_AUTHORISED` when
    // the admission ended, with `NOT_READY` when the binding was released. Each later use answers the same code. Connect
    // again and make a new lease. A closed lease calls it no more, and a lease over the Runtime's own binding never does.
    EndCallback on_end{};
};

class RouteLease;

namespace detail {
struct LeaseShared;
struct RemoteRcShared;
struct BackgroundCall;
// Between two steps of a lease that another thread may come between. Only the SDK's own unit tests are built with
// `LOGOS_SDK_TEST_PAUSES`, and stop a thread there; else it is nothing.
#ifdef LOGOS_SDK_TEST_PAUSES
inline std::atomic<void (*)(std::string_view where) noexcept> test_pause{nullptr};
inline void pause_for_test(std::string_view where) noexcept {
    if (const auto pause = test_pause.load(std::memory_order_acquire)) pause(where);
}
#else
inline constexpr void pause_for_test(std::string_view) noexcept {}
#endif
// `by_set`: the `RouteSet::State` whose close this is.
inline void close_lease(LeaseShared& lease, const std::shared_ptr<void>& by_set) noexcept;
inline bool remote_rc_is_live(const RemoteRcShared& r) noexcept;
}  // namespace detail

// Move-only RAII wrapper for a remote Runtime Control binding acquired via `connect_remote`
// (INTERFACE §2.5, §5.2; IFC-0503/0504/0506/0507). Backed by heap-allocated `detail::RemoteRcShared`
// so moving the wrapper preserves the binding's stable address, registered in the parent `ReleaseSet`
// at `kReleasePhaseRemoteRc` so `_MODULE_destroy()` and failed `_MODULE_init()` always tear it down
// after all child calls, subscriptions, and routes.
class RemoteRuntimeControl {
public:
    RemoteRuntimeControl() noexcept = default;
    explicit RemoteRuntimeControl(std::shared_ptr<detail::RemoteRcShared> shared) noexcept
        : shared_(std::move(shared)) {}

    RemoteRuntimeControl(const RemoteRuntimeControl&) = delete;
    RemoteRuntimeControl& operator=(const RemoteRuntimeControl&) = delete;

    RemoteRuntimeControl(RemoteRuntimeControl&& o) noexcept = default;
    inline RemoteRuntimeControl& operator=(RemoteRuntimeControl&& o) noexcept;
    inline ~RemoteRuntimeControl();

    // Ends the leases over the binding, releases child handles, drains active operations, and invokes
    // `vtable->release(&binding)` once.
    //
    // [ROUTE-LEASE R11; G1409] It waits for all of it: each lease's route is closed by its name, and its subscriptions'
    // end callbacks and its own have run (`NOT_READY`) when this returns. Inside a callback belonging to this binding
    // (IFC-0506), on a thread that may be waited for, a confined module's above all, or under a
    // `NonBlockingThreadGuard`, it cannot: the binding takes no new operation at once, the rest is done in the
    // background, and no handler or callback of the module begins any more for what was made over the binding, the ends
    // included. It says so on standard error; use `release_async` there.
    // Off a confined module's thread a handler that had begun on another thread may still run when this returns.
    // Coroutines that wait for a call are resumed all the same.
    //
    // The destructor, and an assignment to a binding that is held, do the same work without any callback.
    inline void release() noexcept;

    // [ROUTE-LEASE R11; G1409] The release in the background, with every end callback, on any thread. `on_released` is
    // called when all of it is done, as a lease's callbacks are: on the module thread of a confined instance, else on
    // the service thread. `connect_remote` waits a while for a release that is still in the background.
    inline void release_async(DoneCallback on_released = {}) noexcept;

    // Tracked consumer interface bound to this remote Runtime Control binding. All operations acquire
    // `RemoteBindingUse` and return `NOT_READY` once `release()` has begun.
    inline const RouteSet& route_set() const noexcept;

    inline explicit operator bool() const noexcept;

private:
    inline void drop() noexcept;

    std::shared_ptr<detail::RemoteRcShared> shared_;
};

// --- RouteSet (Runtime Control client + route lifecycle container) -------------------------------

class RouteSet {
public:
    RouteSet() noexcept = default;

    static RouteSet create(const Services& services) {
        detail::InstanceCore* core = services.core_ptr();
        if (core == nullptr) return RouteSet{};
        return RouteSet(core->live_runtime_control(), core->release_set, &core->service_thread, nullptr, core);
    }

    static RouteSet from_raw(const logos_runtime_control_binding_t* rc,
                             std::shared_ptr<ReleaseSet> release_set = nullptr, Executor* handoff_exec = nullptr,
                             Executor* resume_exec = nullptr) {
        if (!release_set) release_set = std::make_shared<ReleaseSet>();
        return RouteSet(rc, std::move(release_set), handoff_exec, resume_exec, nullptr);
    }

    RouteSet(const RouteSet&) = delete;
    RouteSet& operator=(const RouteSet&) = delete;

    RouteSet(RouteSet&& o) noexcept : state_(std::move(o.state_)) {}
    RouteSet& operator=(RouteSet&& o) noexcept {
        if (this != &o) {
            close();
            state_ = std::move(o.state_);
        }
        return *this;
    }

    ~RouteSet() { close(); }

    explicit operator bool() const noexcept {
        if (!state_ || state_->rc == nullptr) return false;
        if (state_->is_remote) {
            const auto r = state_->remote_rc.lock();
            return r != nullptr && detail::remote_rc_is_live(*r);
        }
        return true;
    }
    // The prepared Runtime Control calls of this route set that are not released yet.
    std::size_t open_calls() const noexcept { return state_ ? state_->open_rc_calls->size() : 0u; }

    // Releases all prepared calls, subscriptions, and routes opened through this `RouteSet`
    // in strict phase order (calls -> subscriptions -> routes). A call whose completion this is, and the
    // route of one, are handed off (IF l.2043). Beside another close of it, it returns after that one too, and after
    // the callbacks that the other was made in, unless somebody may be waiting for this thread (`may_be_waited_for`).
    // Its leases are closed with it (ROUTE-LEASE R4: never re-opened), and their routes by name. It returns when no
    // hook and no end of one of them runs on another thread (R12), under the same exception: at once when made in one.
    void close() noexcept {
        const std::shared_ptr<State> state = state_;
        if (!state) return;
        state->closes.fetch_add(1, std::memory_order_acq_rel);
        // Its leases first: a use that waits for a lease's background renewal wakes, since this close releases the
        // renewal's prepared call, whose completion then never comes.
        for (const auto& weak : state->take_leases()) {
            if (const auto lease = weak.lock()) detail::close_lease(*lease, state);
        }
        do {
            {
                const State::Closing here(*state);
                for (std::uint64_t cid : state->open_rc_calls->take()) {
                    if (!detail::is_in_completion_of(cid)) {
                        state->release_set->release_one(cid);
                        continue;
                    }
                    catch_all([&] { state->open_rc_calls->add(cid); });  // as `Closing` does with a route
                    if (Executor* ex = state->effective_handoff_exec()) {
                        (void)ex->post(Closure([s = state->release_set, cid] { s->release_one(cid); }));
                    }
                }
                // [S1-C2] Phase 1: Runtime Control subscriptions opened on this RouteSet.
                for (const auto& weak : here.rc_subs) {
                    const auto sub = weak.lock();
                    if (!sub) continue;
                    if (!state->release_set || sub->release_entry_id == 0 ||
                        !state->release_set->release_one(sub->release_entry_id)) {
                        sub->unsubscribe_and_stop(/*second_waits=*/!detail::may_be_waited_for());
                    }
                }
                for (const auto& r : here.routes) r.release();
            }
            // Before the look: what they have made meanwhile goes too.
            if (!detail::may_be_waited_for()) state->wait_lease_callbacks();
            // One look: between two, another close could take what a callback handed off, and be in progress with it.
        } while (!state->release_set->wait_released(state->id, [&] { return state->is_empty(); }));
    }

    // Blocking raw Runtime Control call (refused on confined/non-blocking threads & inside RC end callbacks).
    // Each operation holds what it uses: the module may be entered again on this thread meanwhile, and drop the route
    // set there (INTERFACE l.1924-1928).
    Result<std::vector<std::uint8_t>> call_rc_raw(std::string_view method,
                                                  std::span<const std::uint8_t> params_cbor,
                                                  bool sensitive_resp = false) const {
        return call_rc_raw_in(state_, method, params_cbor, sensitive_resp);
    }

    template <class Req, class Resp>
    Result<Resp> call_rc_typed(std::string_view method, const Req& req, bool sensitive_req = false,
                               bool sensitive_resp = false) const {
        auto enc = encode_checked_request(req, sensitive_req);
        if (!enc) return unexpected(std::move(enc).error());
        const WipeAtEnd wipe_enc(*enc, sensitive_req);
        auto raw = call_rc_raw(method, *enc, sensitive_resp);
        if (!raw) return unexpected(std::move(raw).error());
        const WipeAtEnd wipe_raw(*raw, sensitive_resp);
        return decode_checked_response<Resp>(*raw, sensitive_resp);
    }

    // Prepares an asynchronous raw Runtime Control call (does NOT submit yet).
    Result<PreparedCall> prepare_rc_raw(std::string_view method, std::span<const std::uint8_t> params_cbor,
                                        std::optional<std::uint64_t> timeout_ms, CompletionCallback on_done,
                                        bool sensitive_resp = false) const {
        return prepare_rc_raw_in(state_, method, params_cbor, timeout_ms, std::move(on_done), sensitive_resp);
    }

    template <class Req, class Resp, class OnDone>
    Result<PreparedCall> prepare_rc_typed(std::string_view method, const Req& req,
                                          std::optional<std::uint64_t> timeout_ms, OnDone&& on_done,
                                          bool sensitive_req = false, bool sensitive_resp = false) const {
        auto enc = encode_checked_request(req, sensitive_req);
        if (!enc) return unexpected(std::move(enc).error());
        const WipeAtEnd wipe_enc(*enc, sensitive_req);
        using Fn = std::decay_t<OnDone>;
        Fn fn(std::forward<OnDone>(on_done));
        CompletionCallback cb([fn = std::move(fn), sensitive_resp](Result<std::vector<std::uint8_t>> raw) mutable {
            if (!raw) {
                fn(unexpected(std::move(raw).error()));
                return;
            }
            const WipeAtEnd wipe_raw(*raw, sensitive_resp);
            auto resp = decode_checked_response<Resp>(*raw, sensitive_resp);
            const WipeAtEnd wipe_resp(resp, sensitive_resp);
            fn(std::move(resp));
        });
        return prepare_rc_raw(method, *enc, timeout_ms, std::move(cb), sensitive_resp);
    }

    template <class Req, class Resp>
    AsyncCall<Resp> call_rc_async_typed(std::string_view method, const Req& req,
                                        std::optional<std::uint64_t> timeout_ms = std::nullopt,
                                        bool sensitive_req = false, bool sensitive_resp = false) const {
        if (!state_) return AsyncCall<Resp>(unexpected(Failure(ErrorCode::NotReady, "RouteSet is empty")));
        Executor* resume_ex = state_->effective_resume_exec();
        if (resume_ex == nullptr) {
            return AsyncCall<Resp>(unexpected(Failure(ErrorCode::NotReady, "resume executor unavailable")));
        }
        auto enc = encode_checked_request(req, sensitive_req);
        if (!enc) return AsyncCall<Resp>(unexpected(std::move(enc).error()));
        const WipeAtEnd wipe_enc(*enc, sensitive_req);
        auto cell = std::make_shared<CompletionCell<detail::RawCallOutcome>>(*resume_ex);
        CompletionCallback cb(detail::AnswersWaiter{},
                              [cell, sensitive_resp](Result<std::vector<std::uint8_t>> raw) mutable {
                                  (void)cell->complete(detail::RawCallOutcome(std::move(raw), sensitive_resp));
                              });
        auto prepared = prepare_rc_raw(method, *enc, timeout_ms, std::move(cb), sensitive_resp);
        if (!prepared) return AsyncCall<Resp>(unexpected(std::move(prepared).error()));
        if (auto sub_res = prepared->submit(); !sub_res) {
            prepared->release();
            return AsyncCall<Resp>(unexpected(std::move(sub_res).error()));
        }
        return AsyncCall<Resp>(std::move(*prepared), std::move(cell));
    }

    // [S1-C2, S1-C3] Subscribes to Runtime Control events (`logos.runtime_control.*`) with a
    // bounded delivery queue and single shared `observe_subscription_end` registration per binding
    // (`INTERFACE l.1474-1484`). For `RouteSet::from_raw`, at most one `RouteSet::from_raw` (and no
    // competing manual `observe_subscription_end` observer) may subscribe on a given `rc` binding,
    // and for an acquired `connect_remote` binding the caller must release `rc` before unmapping code.
    Result<Subscription> subscribe_rc_raw_bounded(std::string_view event_name, std::size_t delivery_bound,
                                                  EventCallback on_event, EndCallback on_end = {}) const {
        const std::shared_ptr<State> state = state_;
        if (!state || state->rc == nullptr) {
            return unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is unavailable"));
        }
        if (on_event.unallocated()) return unexpected(module_error("out of memory for the event callback"));
        const detail::InstanceCore::BindingUse use(state->core);
        if (!use) return unexpected(use.refusal());
        const detail::RemoteBindingUse ruse(state->remote_rc, state->is_remote);
        if (!ruse) return unexpected(ruse.refusal());
        if (auto chk = abi_check::check_runtime_control(state->rc); !chk) return unexpected(std::move(chk).error());
        const auto hub = state->ensure_rc_sub_hub();
        if (!hub) return unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is unavailable"));

        if (delivery_bound == 0) delivery_bound = 1;
        auto sub = std::make_shared<detail::SubShared>();
        sub->route_id = 0;
        sub->remote_rc_id = state->remote_rc_id;
        sub->rc_hub_weak = hub;
        sub->release_set = state->release_set;
        sub->core = state->core;
        sub->silence = state->silence;
        sub->handoff_exec = state->effective_handoff_exec();
        sub->delivery_bound = delivery_bound;
        sub->on_event = std::move(on_event);
        sub->on_end = std::move(on_end);

        if (!sub->start_delivery()) {
            return unexpected(module_error("failed to start subscription delivery thread"));
        }
        bool given = false;
        const detail::AtEnd stop([&]() noexcept {
            if (given) return;
            if (sub->release_entry_id == 0 || !sub->release_set->release_one(sub->release_entry_id)) {
                sub->unsubscribe_and_stop();
            }
        });

        const std::uintptr_t ev_tok = detail::TokenRegistry<detail::SubShared>::instance().register_object(sub);
        sub->rc_event_token.store(ev_tok, std::memory_order_release);

        std::string ev(event_name);
        logos_subscription_id_t sid = 0;
        Result<void> st;
        std::optional<ErrorCode> early_end;
        {
            std::lock_guard<std::mutex> op_lock(hub->op_mu);
            if (hub->closed) {
                st = unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is closed"));
            } else {
                st = hub->ensure_observer_locked();
            }
            if (st) {
                {
                    std::lock_guard<std::mutex> slock(hub->subs_mu);
                    hub->pending_sub_ends.clear();
                    hub->subscribing_in_flight = true;
                }
                const detail::AtEnd clear_inflight([&]() noexcept {
                    std::lock_guard<std::mutex> slock(hub->subs_mu);
                    hub->subscribing_in_flight = false;
                    hub->pending_sub_ends.clear();
                });
                st = abi_check::read_status(hub->rc->vtable->subscribe(
                    hub->rc, ev.c_str(), &detail::SubShared::rc_event_trampoline,
                    reinterpret_cast<void*>(ev_tok), &sid));
                if (st) {
                    sub->sub_id.store(sid, std::memory_order_release);
                    sub->subscribed.store(true, std::memory_order_release);
                    sub->release_entry_id = state->release_set->alloc_id();
                    auto rel_entry = std::make_shared<detail::SubReleaseEntry>(sub);
                    rel_entry->within.route_set = state->id;
                    state->release_set->insert_with_id(sub->release_entry_id, std::move(rel_entry),
                                                       kReleasePhaseSubscription);
                    std::lock_guard<std::mutex> slock(hub->subs_mu);
                    auto pit = hub->pending_sub_ends.find(sid);
                    if (pit != hub->pending_sub_ends.end()) {
                        early_end = pit->second;
                        sub->ended_at_binding_now();
                    } else {
                        hub->subs_by_id.emplace(sid, sub);
                    }
                }
            }
        }
        if (!st) return unexpected(std::move(st).error());
        {
            std::lock_guard<std::mutex> lock(state->mu);
            std::erase_if(state->rc_subs, [](const std::weak_ptr<detail::SubShared>& w) { return w.expired(); });
            state->rc_subs.push_back(sub);
        }
        if (early_end.has_value()) sub->signal_runtime_end(*early_end);
        given = true;
        return Subscription(std::move(sub));
    }

    Result<Subscription> subscribe_rc_raw(std::string_view event_name, EventCallback on_event,
                                          EndCallback on_end = {}) const {
        return subscribe_rc_raw_bounded(event_name, kMaxSubscriptionDeliveries, std::move(on_event),
                                        std::move(on_end));
    }

    template <class Ev, class OnEvent>
    Result<Subscription> subscribe_rc(std::string_view event_name, OnEvent&& on_event, EndCallback on_end = {},
                                      bool sensitive = false,
                                      std::size_t delivery_bound = kMaxSubscriptionDeliveries) const {
        using Fn = std::decay_t<OnEvent>;
        Fn fn(std::forward<OnEvent>(on_event));
        EventCallback raw_cb([fn = std::move(fn), name = std::string(event_name),
                              sensitive](std::vector<std::uint8_t> bytes) mutable {
            Result<Ev> ev = unexpected(Failure(ErrorCode::Module));
            catch_all([&] { ev = decode_checked_event<Ev>(bytes, sensitive); });
            if (sensitive) wipe(bytes);
            if (!ev) {
                detail::note_undecodable_event(name);
                return detail::EventDecoded::no;
            }
            const WipeAtEnd wipe_ev(*ev, sensitive);
            fn(*ev);
            return detail::EventDecoded::yes;
        });
        return subscribe_rc_raw_bounded(event_name, delivery_bound, std::move(raw_cb), std::move(on_end));
    }

    // [SPEC INTERFACE §2.5, §5.2; IFC-0503/0504/0506/0507] Acquires a remote Runtime Control binding via the
    // `connect_remote` vtable operation. `endpoint_cbor` encodes `logos.capability_authority.remote_binding_input`.
    // Zero-initializes the output before the call, verifies
    // `out_binding.vtable->schema_root == expected_contract_root` before returning, never invokes `release` on a
    // rejected vtable, and registers the acquired binding in `ReleaseSet` at `kReleasePhaseRemoteRc`.
    Result<RemoteRuntimeControl> connect_remote(std::span<const std::uint8_t> endpoint_cbor,
                                                const std::array<std::uint8_t, 32>& expected_contract_root) const;

    // Materializes an already-established route id into a live `Route` handle. An empty schema is refused with
    // `INVALID_PARAMS` before the binding is asked, as the Nim kit and the Rust SDK refuse it.
    Result<Route> materialize(std::string_view route_id, const std::array<std::uint8_t, 32>& expected_contract_root,
                              std::span<const std::uint8_t> schema_cbor, EndCallback on_end = {},
                              SubEndCallback on_sub_end = {}) const {
        return materialize_in(state_, route_id, expected_contract_root, schema_cbor, std::move(on_end),
                              std::move(on_sub_end));
    }

    // Calls Runtime Control `establish_route` and materializes every returned route.
    Result<OpenedRoutes> open_route(const RouteRequest& req, EndCallback on_end = {},
                                    SubEndCallback on_sub_end = {}) const {
        const std::shared_ptr<State> state = state_;
        RouteRequest effective = req;
        if (effective.request_key.empty()) effective.request_key = fresh_request_key();
        std::vector<std::uint8_t> req_bytes = detail::encode_establish_route_request(effective);
        auto raw = call_rc_raw("establish_route", req_bytes);
        if (!raw) return unexpected(std::move(raw).error());
        auto established = detail::parse_establish_response(*raw);
        if (!established) return unexpected(std::move(established).error());
        OpenedRoutes out;
        out.partial = established->partial;
        std::vector<RouteRecordSummary>& records = established->records;
        out.routes.reserve(records.size());
        for (auto& rec : records) {
            auto mat = materialize_in(state, rec.route_id, effective.contract_root, effective.schema_cbor, on_end,
                                      on_sub_end);
            out.routes.push_back(OpenedRoute{std::move(rec), std::move(mat)});
        }
        return out;
    }

    Result<RouteRecordSummary> renew_route(std::string_view route_id,
                                           std::string_view request_key = {}) const {
        std::string key = request_key.empty() ? fresh_request_key() : std::string(request_key);
        std::vector<std::uint8_t> req_bytes = detail::encode_renew_route_request(route_id, key);
        auto raw = call_rc_raw("renew_route", req_bytes);
        if (!raw) return unexpected(std::move(raw).error());
        return detail::parse_renew_response(*raw);
    }

    // [DECISIONS G339] A fresh `request_key` (R l.3072): 128 random bits from the operating system,
    // as hex, as the Nim kit's `freshKey`. A module that restarts in a new process is the same
    // authenticated consumer, so a key its old process used would replay that process's retained,
    // closed route (R l.3072-3082). Without system randomness (a sandbox that refuses the call): a
    // counter and the wall clock, unique within this process and, unless the clock goes back,
    // across its restarts.
    static std::string fresh_request_key() {
        std::array<std::uint8_t, 16> b{};
        if (!system_random(b)) {
            static std::atomic<std::uint64_t> seq{0};
            const std::uint64_t n = seq.fetch_add(1, std::memory_order_relaxed) + 1;
            const auto t = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
            for (int i = 0; i < 8; ++i) {
                b[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(n >> (8 * i));
                b[static_cast<std::size_t>(8 + i)] = static_cast<std::uint8_t>(t >> (8 * i));
            }
        }
        return request_key_text(b);
    }

    // `sdk-req-` and the 16 bytes as lower-case hex.
    static std::string request_key_text(const std::array<std::uint8_t, 16>& b) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out = "sdk-req-";
        out.reserve(8 + 32);
        for (std::uint8_t x : b) {
            out.push_back(kHex[x >> 4]);
            out.push_back(kHex[x & 0xf]);
        }
        return out;
    }

    // Fills `b` from the operating system's random source: `arc4random_buf` (cannot fail) on Apple,
    // Android and the BSDs, `getentropy` on Linux, `BCryptGenRandom` on Windows; `false` when there is none or the
    // call is refused.
    static bool system_random(std::array<std::uint8_t, 16>& b) noexcept {
#if defined(__APPLE__) || defined(__ANDROID__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__)
        ::arc4random_buf(b.data(), b.size());
        return true;
#elif defined(__linux__)
        return ::getentropy(b.data(), b.size()) == 0;
#elif defined(_WIN32)
        return detail::win32::random_bytes(b.data(), static_cast<unsigned long>(b.size()));
#else
        (void)b;
        return false;
#endif
    }

    Result<RouteState> close_route(std::string_view route_id,
                                   std::optional<std::string_view> reason = std::nullopt) const {
        std::vector<std::uint8_t> req_bytes = detail::encode_close_route_request(route_id, reason);
        auto raw = call_rc_raw("close_route", req_bytes);
        if (!raw) return unexpected(std::move(raw).error());
        return detail::parse_close_response(*raw);
    }

    // [S1-C1] Non-blocking prepared `establish_route` + off-thread materialization (on the Runtime
    // completion worker, never blocking a confined module thread or UI thread).
    template <class OnDone>
    Result<PreparedCall> prepare_open_route(const RouteRequest& req, std::optional<std::uint64_t> timeout_ms,
                                            OnDone&& on_done, EndCallback on_end = {},
                                            SubEndCallback on_sub_end = {}) const {
        const std::shared_ptr<State> state = state_;
        if (!state || state->rc == nullptr) {
            return unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is unavailable"));
        }
        RouteRequest effective = req;
        if (effective.request_key.empty()) effective.request_key = fresh_request_key();
        std::vector<std::uint8_t> req_bytes = detail::encode_establish_route_request(effective);
        const std::uint64_t gen = state->closes.load(std::memory_order_acquire);
        auto shared_entry = std::make_shared<std::weak_ptr<PreparedCallEntry>>();
        auto shared_call_id = std::make_shared<std::uint64_t>(0);
        auto mod_cbs = detail::ModuleCallbacks::for_core(state->core);

        using Fn = std::decay_t<OnDone>;
        auto user_fn = std::make_shared<Fn>(std::forward<OnDone>(on_done));

        CompletionCallback on_worker([state, gen, shared_entry, shared_call_id, mod_cbs,
                                      contract_root = effective.contract_root,
                                      schema_cbor = std::move(effective.schema_cbor), on_end = std::move(on_end),
                                      on_sub_end = std::move(on_sub_end),
                                      user_fn = std::move(user_fn)](Result<std::vector<std::uint8_t>> raw) mutable {
            const auto entry = shared_entry->lock();
            Result<OpenedRoutes> res = materialize_established_if_open(
                state, gen, entry.get(), std::move(raw), contract_root, schema_cbor, on_end, on_sub_end);
            auto guard = std::make_shared<detail::UnconsumedRoutes>(std::move(res), state);
            if (mod_cbs) {
                detail::ModuleCallbacks::post(mod_cbs, [core = state->core, cid = *shared_call_id,
                                                        rrc_id = state->remote_rc_id, guard,
                                                        silence = state->silence,
                                                        user_fn = std::move(user_fn)]() mutable {
                    if (detail::instance_failed(core) || detail::silenced(silence)) return;
                    const detail::ActiveCompletionGuard posted(cid, 0);
                    const detail::ActiveRemoteRcCallbackGuard posted_remote(rrc_id);
                    Result<OpenedRoutes> delivered = guard->take();
                    if (!catch_all([&] { (*user_fn)(std::move(delivered)); })) {
                        if (core != nullptr) core->mark_failed_and_report("async_completion", /*deferred=*/true);
                    }
                });
                return;
            }
            if (detail::instance_failed(state->core) || detail::silenced(state->silence)) return;
            Result<OpenedRoutes> delivered = guard->take();
            if (!catch_all([&] { (*user_fn)(std::move(delivered)); })) {
                if (state->core != nullptr) state->core->mark_failed_and_report("async_completion", /*deferred=*/true);
            }
        });

        return prepare_rc_worker_in(state, "establish_route", req_bytes, timeout_ms, std::move(on_worker),
                                    CompletionCallback{}, false, shared_entry.get(), shared_call_id.get(), mod_cbs);
    }

    // [S1-C1] C++20 coroutine awaitable for `establish_route` + off-thread materialization.
    // Materialized routes are carried through `detail::UnconsumedRoutes`, so dropping the returned
    // awaitable un-awaited releases them immediately without leaking handles in `RouteSet`.
    AsyncCall<OpenedRoutes> open_route_async(const RouteRequest& req,
                                             std::optional<std::uint64_t> timeout_ms = std::nullopt,
                                             EndCallback on_end = {}, SubEndCallback on_sub_end = {}) const {
        const std::shared_ptr<State> state = state_;
        if (!state || state->rc == nullptr) {
            return AsyncCall<OpenedRoutes>(
                unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is unavailable")));
        }
        Executor* resume_ex = state->effective_resume_exec();
        if (resume_ex == nullptr) {
            return AsyncCall<OpenedRoutes>(
                unexpected(Failure(ErrorCode::NotReady, "resume executor unavailable")));
        }
        RouteRequest effective = req;
        if (effective.request_key.empty()) effective.request_key = fresh_request_key();
        std::vector<std::uint8_t> req_bytes = detail::encode_establish_route_request(effective);
        const std::uint64_t gen = state->closes.load(std::memory_order_acquire);
        auto shared_entry = std::make_shared<std::weak_ptr<PreparedCallEntry>>();
        auto cell = std::make_shared<CompletionCell<detail::UnconsumedRoutes>>(*resume_ex);

        CompletionCallback on_worker([state, gen, shared_entry, cell, contract_root = effective.contract_root,
                                      schema_cbor = std::move(effective.schema_cbor), on_end = std::move(on_end),
                                      on_sub_end = std::move(on_sub_end)](
                                         Result<std::vector<std::uint8_t>> raw) mutable {
            // [S1-R2] Always settle `cell` even if materialization throws (e.g. `std::bad_alloc`).
            Result<OpenedRoutes> res = unexpected(module_error("out of memory"));
            if (!catch_all([&] {
                    const auto entry = shared_entry->lock();
                    res = materialize_established_if_open(
                        state, gen, entry.get(), std::move(raw), contract_root, schema_cbor, on_end, on_sub_end);
                })) {
                if (state->core != nullptr) state->core->mark_failed_and_report("open_route_async", /*deferred=*/true);
            }
            (void)cell->complete(detail::UnconsumedRoutes(std::move(res), state));
        });
        // Waiter fallback only when released without completing or on failed instance.
        CompletionCallback on_waiter_fallback(
            detail::AnswersWaiter{}, [cell, state](Result<std::vector<std::uint8_t>> raw) mutable {
                Failure f = raw ? Failure(ErrorCode::Cancelled, "async call released without a completion")
                                : std::move(raw).error();
                (void)cell->complete(detail::UnconsumedRoutes(unexpected(std::move(f)), state));
            });

        auto prepared = prepare_rc_worker_in(state, "establish_route", req_bytes, timeout_ms, std::move(on_worker),
                                             std::move(on_waiter_fallback), false, shared_entry.get(), nullptr,
                                             nullptr);
        if (!prepared) return AsyncCall<OpenedRoutes>(unexpected(std::move(prepared).error()));
        if (auto sub_res = prepared->submit(); !sub_res) {
            prepared->release();
            return AsyncCall<OpenedRoutes>(unexpected(std::move(sub_res).error()));
        }
        return AsyncCall<OpenedRoutes>(std::move(*prepared), std::move(cell));
    }

    template <class OnDone>
    Result<PreparedCall> prepare_renew_route(std::string_view route_id, std::optional<std::uint64_t> timeout_ms,
                                             OnDone&& on_done, std::string_view request_key = {}) const {
        std::string key = request_key.empty() ? fresh_request_key() : std::string(request_key);
        std::vector<std::uint8_t> req_bytes = detail::encode_renew_route_request(route_id, key);
        using Fn = std::decay_t<OnDone>;
        Fn fn(std::forward<OnDone>(on_done));
        CompletionCallback cb([fn = std::move(fn)](Result<std::vector<std::uint8_t>> raw) mutable {
            if (!raw) {
                fn(unexpected(std::move(raw).error()));
                return;
            }
            fn(detail::parse_renew_response(*raw));
        });
        return prepare_rc_raw("renew_route", req_bytes, timeout_ms, std::move(cb));
    }

    AsyncCall<RouteRecordSummary> renew_route_async(std::string_view route_id,
                                                    std::optional<std::uint64_t> timeout_ms = std::nullopt,
                                                    std::string_view request_key = {}) const {
        if (!state_) return AsyncCall<RouteRecordSummary>(unexpected(Failure(ErrorCode::NotReady, "RouteSet is empty")));
        Executor* resume_ex = state_->effective_resume_exec();
        if (resume_ex == nullptr) {
            return AsyncCall<RouteRecordSummary>(
                unexpected(Failure(ErrorCode::NotReady, "resume executor unavailable")));
        }
        std::string key = request_key.empty() ? fresh_request_key() : std::string(request_key);
        std::vector<std::uint8_t> req_bytes = detail::encode_renew_route_request(route_id, key);
        auto cell = std::make_shared<CompletionCell<detail::RawCallOutcome>>(*resume_ex);
        CompletionCallback cb(detail::AnswersWaiter{}, [cell](Result<std::vector<std::uint8_t>> raw) mutable {
            (void)cell->complete(detail::RawCallOutcome(std::move(raw), false));
        });
        auto prepared = prepare_rc_raw("renew_route", req_bytes, timeout_ms, std::move(cb));
        if (!prepared) return AsyncCall<RouteRecordSummary>(unexpected(std::move(prepared).error()));
        if (auto sub_res = prepared->submit(); !sub_res) {
            prepared->release();
            return AsyncCall<RouteRecordSummary>(unexpected(std::move(sub_res).error()));
        }
        return AsyncCall<RouteRecordSummary>(std::move(*prepared), std::move(cell));
    }

    template <class OnDone>
    Result<PreparedCall> prepare_close_route(std::string_view route_id, std::optional<std::uint64_t> timeout_ms,
                                             OnDone&& on_done,
                                             std::optional<std::string_view> reason = std::nullopt) const {
        std::vector<std::uint8_t> req_bytes = detail::encode_close_route_request(route_id, reason);
        using Fn = std::decay_t<OnDone>;
        Fn fn(std::forward<OnDone>(on_done));
        CompletionCallback cb([fn = std::move(fn)](Result<std::vector<std::uint8_t>> raw) mutable {
            if (!raw) {
                fn(unexpected(std::move(raw).error()));
                return;
            }
            fn(detail::parse_close_response(*raw));
        });
        return prepare_rc_raw("close_route", req_bytes, timeout_ms, std::move(cb));
    }

    AsyncCall<RouteState> close_route_async(std::string_view route_id,
                                            std::optional<std::uint64_t> timeout_ms = std::nullopt,
                                            std::optional<std::string_view> reason = std::nullopt) const {
        if (!state_) return AsyncCall<RouteState>(unexpected(Failure(ErrorCode::NotReady, "RouteSet is empty")));
        Executor* resume_ex = state_->effective_resume_exec();
        if (resume_ex == nullptr) {
            return AsyncCall<RouteState>(unexpected(Failure(ErrorCode::NotReady, "resume executor unavailable")));
        }
        std::vector<std::uint8_t> req_bytes = detail::encode_close_route_request(route_id, reason);
        auto cell = std::make_shared<CompletionCell<detail::RawCallOutcome>>(*resume_ex);
        CompletionCallback cb(detail::AnswersWaiter{}, [cell](Result<std::vector<std::uint8_t>> raw) mutable {
            (void)cell->complete(detail::RawCallOutcome(std::move(raw), false));
        });
        auto prepared = prepare_rc_raw("close_route", req_bytes, timeout_ms, std::move(cb));
        if (!prepared) return AsyncCall<RouteState>(unexpected(std::move(prepared).error()));
        if (auto sub_res = prepared->submit(); !sub_res) {
            prepared->release();
            return AsyncCall<RouteState>(unexpected(std::move(sub_res).error()));
        }
        return AsyncCall<RouteState>(std::move(*prepared), std::move(cell));
    }

    // [ROUTE-LEASE] A lease on one route of `request` (cardinality single): renewed ahead of its expiry, re-opened after
    // its end, compared with `options.clock` at each use. It opens the route at its first use, with `request`'s key, or a
    // fresh one when that is empty; every later open has a fresh key (R4). No Runtime Control call is made here.
    Result<RouteLease> lease(const RouteRequest& request, LeaseOptions options = {}) const;

private:
    friend struct detail::BackgroundCall;
    friend struct detail::LeaseShared;
    friend struct detail::RemoteRcShared;

    struct State final : detail::RouteForgetter {
        const std::uint64_t id = ReleaseSet::alloc_id();
        const logos_runtime_control_binding_t* rc = nullptr;
        std::shared_ptr<ReleaseSet> release_set;
        Executor* handoff_exec = nullptr;
        Executor* resume_exec = nullptr;
        detail::InstanceCore* core = nullptr;
        std::weak_ptr<detail::RemoteRcShared> remote_rc;
        std::uint64_t remote_rc_id = 0;
        bool is_remote = false;
        detail::Silence silence;  // a remote binding's
        std::mutex mu;
        const std::shared_ptr<detail::OpenCalls> open_rc_calls = std::make_shared<detail::OpenCalls>();
        std::vector<std::weak_ptr<detail::SubShared>> rc_subs;
        std::shared_ptr<detail::RcSubHub> raw_rc_sub_hub;  // owned here for `from_raw` (`core == nullptr`) or remote RC
        std::shared_ptr<LazyServiceThread> raw_handoff;    // lazy fallback handoff for `from_raw` without `handoff_exec`
        std::vector<Route> routes;
        std::atomic<std::uint64_t> closes{0};  // how often `close` began: a lease made before is closed
        std::vector<std::weak_ptr<detail::LeaseShared>> leases;  // made on this set, closed by its `close`
        std::mutex callbacks_mu;  // nothing else is taken under it
        std::condition_variable callbacks_cv;
        std::size_t lease_callbacks = 0;  // threads in a `LeaseCallback`

        ~State() override {
            // [S1-C3] For `RouteSet::from_raw` or remote RC child sets, unregister the hub when `State` ends.
            if ((core == nullptr || is_remote) && raw_rc_sub_hub) raw_rc_sub_hub->close();
            if (!raw_handoff) return;
            if (raw_handoff->runs_on_this_thread()) {  // the last user was a lease's task on it: another one joins it
                catch_all([&] { std::thread([h = std::move(raw_handoff)] { h->close(); }).detach(); });
                return;
            }
            raw_handoff->close();
        }

        void close_raw_rc_sub_hub() noexcept {
            std::shared_ptr<detail::RcSubHub> hub;
            {
                std::lock_guard<std::mutex> lock(mu);
                hub = raw_rc_sub_hub;
            }
            if (hub) hub->close();
        }

        std::shared_ptr<LazyServiceThread> ensure_raw_handoff() {
            std::lock_guard<std::mutex> lock(mu);
            if (!raw_handoff) raw_handoff = std::make_shared<LazyServiceThread>();
            return raw_handoff;
        }

        std::shared_ptr<detail::RcSubHub> ensure_rc_sub_hub() {
            if (core != nullptr && !is_remote) {
                std::lock_guard<std::mutex> lock(core->rc_sub_hub_mu);
                if (!core->rc_sub_hub) {
                    core->rc_sub_hub = std::make_shared<detail::RcSubHub>(rc, &core->service_thread, core);
                }
                return std::static_pointer_cast<detail::RcSubHub>(core->rc_sub_hub);
            }
            std::lock_guard<std::mutex> lock(mu);
            if (!raw_rc_sub_hub) {
                raw_rc_sub_hub = std::make_shared<detail::RcSubHub>(rc, effective_handoff_exec(), core, remote_rc,
                                                                    remote_rc_id, is_remote);
            }
            return raw_rc_sub_hub;
        }

        std::vector<std::weak_ptr<detail::LeaseShared>> take_leases() noexcept {
            std::lock_guard<std::mutex> lock(mu);
            return std::exchange(leases, {});
        }
        std::vector<std::weak_ptr<detail::LeaseShared>> known_leases() noexcept {
            std::vector<std::weak_ptr<detail::LeaseShared>> out;
            std::lock_guard<std::mutex> lock(mu);
            catch_all([&] { out = leases; });
            return out;
        }

        // [ROUTE-LEASE R12] This thread runs a callback of one of the set's leases, or is about to: a close on another
        // thread waits for it, and so it waits for no other close itself.
        struct LeaseCallback {
            const std::shared_ptr<State> state;
            const detail::InOperation here;
            explicit LeaseCallback(std::shared_ptr<State> s) noexcept : state(std::move(s)) {
                std::lock_guard<std::mutex> lock(state->callbacks_mu);
                ++state->lease_callbacks;
            }
            LeaseCallback(const LeaseCallback&) = delete;
            LeaseCallback& operator=(const LeaseCallback&) = delete;
            ~LeaseCallback() {
                std::lock_guard<std::mutex> lock(state->callbacks_mu);
                if (--state->lease_callbacks == 0) state->callbacks_cv.notify_all();
            }
        };
        void wait_lease_callbacks() noexcept {
            std::unique_lock<std::mutex> lock(callbacks_mu);
            callbacks_cv.wait(lock, [this] { return lease_callbacks == 0; });
        }

        // A route that was released, which the set need not hold for its close any more.
        void forget(std::uint64_t route_id) noexcept {
            std::lock_guard<std::mutex> lock(mu);
            std::erase_if(routes, [&](const Route& r) { return r.route_id() == route_id; });
        }
        void forget_route(std::uint64_t route_id) noexcept override { forget(route_id); }

        // A close in progress, and the routes/subscriptions it took. One that was handed off goes back at its end:
        // a close on a thread that waits is the first there, and so waits for the callback that this one is in.
        struct Closing {
            State& state;
            const ReleaseSet::InProgress in_progress;
            std::vector<Route> routes;
            std::vector<std::weak_ptr<detail::SubShared>> rc_subs;
            explicit Closing(State& s) noexcept : state(s), in_progress(*s.release_set, s.id) {
                std::lock_guard<std::mutex> lock(s.mu);
                routes.swap(s.routes);
                rc_subs.swap(s.rc_subs);
            }
            Closing(const Closing&) = delete;
            Closing& operator=(const Closing&) = delete;
            ~Closing() {
                std::erase_if(routes, [&](const Route& r) { return !state.release_set->lookup(r.route_id()); });
                std::erase_if(rc_subs, [](const std::weak_ptr<detail::SubShared>& w) {
                    const auto s = w.lock();
                    return !s || s->worker_done();
                });
                std::lock_guard<std::mutex> lock(state.mu);
                if (state.routes.empty()) {
                    state.routes.swap(routes);
                } else {
                    catch_all([&] { state.routes.insert(state.routes.end(), routes.begin(), routes.end()); });
                }
                if (state.rc_subs.empty()) {
                    state.rc_subs.swap(rc_subs);
                } else {
                    catch_all([&] { state.rc_subs.insert(state.rc_subs.end(), rc_subs.begin(), rc_subs.end()); });
                }
            }
        };
        bool is_empty() noexcept {
            std::lock_guard<std::mutex> lock(mu);
            std::erase_if(rc_subs, [](const std::weak_ptr<detail::SubShared>& w) {
                const auto s = w.lock();
                return !s || s->worker_done();
            });
            return routes.empty() && open_rc_calls->size() == 0 && rc_subs.empty();
        }

        Executor* effective_resume_exec() noexcept {
            if (core != nullptr) return core->resume_executor_ensure_started();
            return resume_exec != nullptr ? resume_exec : handoff_exec;
        }

        Executor* effective_handoff_exec() noexcept {
            if (core != nullptr) return &core->service_thread;
            return handoff_exec;
        }
    };

    // The blocking and the prepared Runtime Control call on `state`, which they hold while they use it.
    // `during_closing`: also over a remote binding whose release has begun, which waits for it. `asked`: set once the
    // binding is asked, so that a refusal of this SDK's own is told from the Runtime's.
    static Result<std::vector<std::uint8_t>> call_rc_raw_in(const std::shared_ptr<State> state, std::string_view method,
                                                            std::span<const std::uint8_t> params_cbor,
                                                            bool sensitive_resp = false, bool during_closing = false,
                                                            bool* asked = nullptr) {
        if (!state || state->rc == nullptr) {
            return unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is unavailable"));
        }
        if (is_non_blocking_thread()) {
            return unexpected(Failure(ErrorCode::NotReady,
                                      "blocking Runtime Control call is forbidden on a confined or non-blocking thread"));
        }
        const detail::InstanceCore::BindingUse use(state->core);
        if (!use) return unexpected(use.refusal());
        const detail::RemoteBindingUse ruse(state->remote_rc, state->is_remote, during_closing);
        if (!ruse) return unexpected(ruse.refusal());
        if (auto chk = abi_check::check_runtime_control(state->rc); !chk) return unexpected(std::move(chk).error());
        std::string m(method);
        std::uint8_t* out_ptr = nullptr;
        std::size_t out_len = 0;
        if (asked != nullptr) *asked = true;
        const logos_result_t r =
            state->rc->vtable->call(state->rc, m.c_str(), params_cbor.data(), params_cbor.size(), &out_ptr, &out_len);
        // Also when the copy below throws.
        const detail::AtEnd release_buf([&]() noexcept {
            if (out_ptr != nullptr) {
                if (sensitive_resp && out_len > 0) secure_zero(out_ptr, out_len);
                catch_all([&] { state->rc->vtable->release_response(state->rc, out_ptr, out_len); });
            }
        });
        auto st = abi_check::read_status(r);
        if (!st) return unexpected(std::move(st).error());
        if (out_ptr == nullptr || out_len == 0)
            return unexpected(module_error("Runtime Control call returned empty OK response"));
        return std::vector<std::uint8_t>(out_ptr, out_ptr + out_len);
    }

    static Result<PreparedCall> prepare_rc_raw_in(const std::shared_ptr<State> state, std::string_view method,
                                                  std::span<const std::uint8_t> params_cbor,
                                                  std::optional<std::uint64_t> timeout_ms, CompletionCallback on_done,
                                                  bool sensitive_resp = false) {
        return prepare_rc_worker_in(state, method, params_cbor, timeout_ms, CompletionCallback{}, std::move(on_done),
                                    sensitive_resp, nullptr, nullptr, detail::ModuleCallbacks::for_core(state ? state->core : nullptr));
    }

    static Result<PreparedCall> prepare_rc_worker_in(const std::shared_ptr<State> state, std::string_view method,
                                                     std::span<const std::uint8_t> params_cbor,
                                                     std::optional<std::uint64_t> timeout_ms,
                                                     CompletionCallback on_worker, CompletionCallback on_done,
                                                     bool sensitive_resp,
                                                     std::weak_ptr<PreparedCallEntry>* out_entry,
                                                     std::uint64_t* out_call_id,
                                                     std::shared_ptr<detail::ModuleCallbacks> mod_cbs,
                                                     detail::CallOutlives outlives = detail::CallOutlives::Nothing) {
        if (!state || state->rc == nullptr) {
            return unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is unavailable"));
        }
        if (on_done.unallocated() || on_worker.unallocated()) {
            return unexpected(module_error("out of memory for the completion callback"));
        }
        const detail::InstanceCore::BindingUse use(state->core);
        if (!use) return unexpected(use.refusal());
        const detail::RemoteBindingUse ruse(state->remote_rc, state->is_remote,
                                            outlives == detail::CallOutlives::BindingRelease);
        if (!ruse) return unexpected(ruse.refusal());
        if (auto chk = abi_check::check_runtime_control(state->rc); !chk) return unexpected(std::move(chk).error());

        const bool of_the_set = outlives == detail::CallOutlives::Nothing;  // whose close cancels it
        const std::uint64_t call_id = state->release_set->alloc_id();
        auto box = std::make_shared<detail::ConsumerCallBox>();
        box->call_id = call_id;
        box->remote_rc_id = state->remote_rc_id;
        if (of_the_set) box->open = state->open_rc_calls;
        box->on_done = std::move(on_done);
        box->on_worker = std::move(on_worker);
        box->core = state->core;
        box->silence = state->silence;
        box->callbacks = std::move(mod_cbs);
        box->sensitive = sensitive_resp;

        auto entry = std::make_shared<PreparedCallEntry>();
        entry->keepalive = box;
        if (of_the_set) entry->within.route_set = state->id;
        if (out_entry != nullptr) *out_entry = entry;
        if (out_call_id != nullptr) *out_call_id = call_id;

        logos_async_options_t opts{};
        opts.abi_version = kAsyncCallAbiVersion;
        opts.struct_size = sizeof(opts);
        opts.has_timeout = timeout_ms.has_value();
        opts.timeout_ms = timeout_ms.value_or(0u);

        logos_async_callbacks_t cbs{};
        cbs.abi_version = kAsyncCallAbiVersion;
        cbs.struct_size = sizeof(cbs);
        cbs.complete = &detail::ConsumerCallBox::on_complete;
        cbs.user_data = box.get();

        const std::string m(method);
        if (of_the_set) state->open_rc_calls->add(call_id);
        Result<void> st;
        {
            PreparedCallEntry::Preparing preparing(*entry);
            state->release_set->insert_with_id(call_id, entry, kReleasePhaseCall);
            st = abi_check::read_status(state->rc->vtable->prepare_call(
                state->rc, m.c_str(), params_cbor.data(), params_cbor.size(), &opts, &cbs, &entry->call));
            if (st) st = abi_check::check_async_call(&entry->call);
            if (st) preparing.prepared();
        }
        if (!st) {
            state->release_set->release_and_wait(call_id);
            return unexpected(std::move(st).error());
        }
        return PreparedCall(state->release_set, state->effective_handoff_exec(), call_id, std::move(entry));
    }

    // [S1-C1] Materializes established routes on the Runtime completion worker, checking `state->closes != gen`
    // and call cancellation/release before every iteration and under `state->mu` before recording each route.
    static Result<OpenedRoutes> materialize_established_if_open(
        const std::shared_ptr<State>& state, std::uint64_t gen, PreparedCallEntry* entry,
        Result<std::vector<std::uint8_t>> raw, const std::array<std::uint8_t, 32>& contract_root,
        std::span<const std::uint8_t> schema_cbor, const EndCallback& on_end, const SubEndCallback& on_sub_end) {
        auto is_closed = [&]() noexcept {
            return !state || state->closes.load(std::memory_order_acquire) != gen ||
                   (entry != nullptr && entry->is_stopping());
        };
        if (is_closed()) return unexpected(Failure(ErrorCode::NotReady, "RouteSet is closed"));
        if (!raw) return unexpected(std::move(raw).error());
        auto established = detail::parse_establish_response(*raw);
        if (!established) return unexpected(std::move(established).error());
        OpenedRoutes out;
        out.partial = established->partial;
        out.routes.reserve(established->records.size());
        auto cleanup_partial = [&]() noexcept {
            for (auto& item : out.routes) {
                if (item.route && *item.route) {
                    const std::uint64_t rid = item.route->route_id();
                    item.route->release();
                    if (state) state->forget(rid);
                }
            }
            out.routes.clear();
        };
        for (auto& rec : established->records) {
            if (is_closed()) {
                cleanup_partial();
                return unexpected(Failure(ErrorCode::NotReady, "RouteSet is closed"));
            }
            auto mat = materialize_in_checked(state, gen, entry, rec.route_id, contract_root, schema_cbor, on_end,
                                              on_sub_end);
            if (!mat && is_closed()) {
                cleanup_partial();
                return unexpected(Failure(ErrorCode::NotReady, "RouteSet is closed"));
            }
            out.routes.push_back(OpenedRoute{std::move(rec), std::move(mat)});
        }
        return out;
    }

    static Result<Route> materialize_in_checked(const std::shared_ptr<State>& state, std::uint64_t gen,
                                                PreparedCallEntry* entry, std::string_view route_id,
                                                const std::array<std::uint8_t, 32>& expected_contract_root,
                                                std::span<const std::uint8_t> schema_cbor, EndCallback on_end,
                                                SubEndCallback on_sub_end) {
        if (!state || state->rc == nullptr) {
            return unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is unavailable"));
        }
        const detail::InstanceCore::BindingUse use(state->core);
        if (!use) return unexpected(use.refusal());
        const detail::RemoteBindingUse ruse(state->remote_rc, state->is_remote);
        if (!ruse) return unexpected(ruse.refusal());
        if (schema_cbor.empty()) return unexpected(Failure(ErrorCode::InvalidParams, "an empty schema"));
        if (auto chk = abi_check::check_runtime_control(state->rc); !chk) return unexpected(std::move(chk).error());
        std::string rid(route_id);
        logos_route_handle_t raw{};
        const logos_result_t r = state->rc->vtable->materialize_route(
            state->rc, rid.c_str(), expected_contract_root.data(), schema_cbor.data(), schema_cbor.size(), &raw);
        auto st = abi_check::read_status(r);
        if (!st) return unexpected(std::move(st).error());
        auto route = Route::from_raw(raw, state->release_set, state->effective_handoff_exec(), state->resume_exec,
                                     state->core, std::move(on_end), std::move(on_sub_end), state->id, state->silence);
        if (!route) return unexpected(std::move(route).error());
        bool raced_close = false;
        {
            std::lock_guard<std::mutex> lock(state->mu);
            if (state->closes.load(std::memory_order_acquire) != gen ||
                (entry != nullptr && entry->is_stopping())) {
                raced_close = true;
            } else {
                state->routes.push_back(*route);
            }
        }
        if (raced_close) {
            route->release();
            return unexpected(Failure(ErrorCode::NotReady, "RouteSet is closed"));
        }
        return route;
    }

    static Result<Route> materialize_in(const std::shared_ptr<State> state, std::string_view route_id,
                                        const std::array<std::uint8_t, 32>& expected_contract_root,
                                        std::span<const std::uint8_t> schema_cbor, EndCallback on_end,
                                        SubEndCallback on_sub_end) {
        if (!state || state->rc == nullptr) {
            return unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is unavailable"));
        }
        const detail::InstanceCore::BindingUse use(state->core);
        if (!use) return unexpected(use.refusal());
        const detail::RemoteBindingUse ruse(state->remote_rc, state->is_remote);
        if (!ruse) return unexpected(ruse.refusal());
        // [SPEC INTERFACE l.3902] `schema_cbor` holds one schema response, at least one byte.
        if (schema_cbor.empty()) return unexpected(Failure(ErrorCode::InvalidParams, "an empty schema"));
        if (auto chk = abi_check::check_runtime_control(state->rc); !chk) return unexpected(std::move(chk).error());
        std::string rid(route_id);
        logos_route_handle_t raw{};
        const logos_result_t r = state->rc->vtable->materialize_route(
            state->rc, rid.c_str(), expected_contract_root.data(), schema_cbor.data(), schema_cbor.size(), &raw);
        auto st = abi_check::read_status(r);
        if (!st) return unexpected(std::move(st).error());
        auto route = Route::from_raw(raw, state->release_set, state->effective_handoff_exec(), state->resume_exec,
                                     state->core, std::move(on_end), std::move(on_sub_end), state->id, state->silence);
        if (!route) return unexpected(std::move(route).error());
        {
            std::lock_guard<std::mutex> lock(state->mu);
            state->routes.push_back(*route);
        }
        return route;
    }

    RouteSet(const logos_runtime_control_binding_t* rc, std::shared_ptr<ReleaseSet> release_set,
             Executor* handoff_exec, Executor* resume_exec, detail::InstanceCore* core) {
        state_ = std::make_shared<State>();
        state_->rc = rc;
        state_->release_set = release_set ? std::move(release_set) : std::make_shared<ReleaseSet>();
        state_->handoff_exec = handoff_exec;
        state_->resume_exec = resume_exec;
        state_->core = core;
    }

    static RouteSet make_remote_child(const logos_runtime_control_binding_t* rc,
                                      std::shared_ptr<ReleaseSet> release_set, Executor* handoff_exec,
                                      Executor* resume_exec, detail::InstanceCore* core,
                                      std::weak_ptr<detail::RemoteRcShared> remote, std::uint64_t remote_id,
                                      detail::Silence silence) {
        RouteSet rs(rc, std::move(release_set), handoff_exec, resume_exec, core);
        rs.state_->remote_rc = std::move(remote);
        rs.state_->remote_rc_id = remote_id;
        rs.state_->is_remote = true;
        rs.state_->silence = std::move(silence);
        return rs;
    }

    // [ROUTE-LEASE R11] Ends the leases over a remote binding that is released, before the set closes.
    inline void end_leases() noexcept;

    void close_remote_rc_sub_hub() noexcept {
        if (state_) state_->close_raw_rc_sub_hub();
    }

    std::shared_ptr<State> state_;
};

// --- RemoteRuntimeControl shared state & ReleaseSet integration (IFC-0503/0504/0506/0507) --------

namespace detail {

struct RemoteRcShared : std::enable_shared_from_this<RemoteRcShared> {
    const std::uint64_t id = ReleaseSet::alloc_id();
    // Stable heap address for the binding's full lifetime: moving `RemoteRuntimeControl` never moves `binding`.
    logos_runtime_control_binding_t binding{nullptr, nullptr};
    bool open_admission = false;  // its endpoint asked for Open Admission, and not for Mutual Runtime Enrollment
    std::shared_ptr<ReleaseSet> release_set;
    std::uint64_t release_entry_id = 0;
    Executor* handoff_exec = nullptr;
    Executor* resume_exec = nullptr;
    std::weak_ptr<LazyServiceThread> fallback_handoff;
    InstanceCore* core = nullptr;

    RouteSet child_routes;

    mutable std::mutex op_mu;
    std::condition_variable op_cv;
    std::size_t in_flight = 0;
    bool closing = false;
    bool binding_released = false;
    bool release_invoked = false;
    bool begun = false;  // the release, and whether it tells was decided
    bool done = false;
    std::vector<DoneCallback> on_released;
    // Read by everything that was made over the binding (`Silence`).
    const std::shared_ptr<std::atomic<bool>> silent = std::make_shared<std::atomic<bool>>(false);

    // This thread may wait for the release: it is in no callback, of the binding or another (IFC-0506), nobody may be
    // waiting for it, and blocking calls are not refused on it.
    bool may_wait_here() const noexcept {
        return !is_in_remote_rc_callback(id) && !may_be_waited_for() && !is_non_blocking_thread();
    }

    // The release begins: no new operation. The first one says whether the module is told (`loud`), and a later one,
    // the owner's destructor or destroy's sweep, does not change that. True for the first.
    bool begin(bool loud) noexcept {
        std::lock_guard<std::mutex> lock(op_mu);
        closing = true;
        if (begun) return false;
        begun = true;
        if (!loud) silent->store(true, std::memory_order_release);
        return true;
    }

    bool enter_op(bool allow_during_closing) noexcept {
        std::lock_guard<std::mutex> lock(op_mu);
        if (binding_released || (!allow_during_closing && closing) || binding.vtable == nullptr) return false;
        ++in_flight;
        return true;
    }

    void leave_op() noexcept {
        std::lock_guard<std::mutex> lock(op_mu);
        if (in_flight > 0) --in_flight;
        if (in_flight == 0) op_cv.notify_all();
    }

    bool is_live() const noexcept {
        std::lock_guard<std::mutex> lock(op_mu);
        return !closing && !binding_released && binding.vtable != nullptr && binding.state != nullptr;
    }

    void release_now() noexcept {
        (void)begin(/*loud=*/false);
        // [ROUTE-LEASE R11] Each lease's route is closed by its name over the binding, and its consumer told, first.
        child_routes.end_leases();
        // Close all child leases, prepared calls, RC subscriptions, and routes BEFORE closing the remote
        // RcSubHub and BEFORE invoking `vtable->release(&binding)` (IFC-0507).
        child_routes.close();
        child_routes.close_remote_rc_sub_hub();
        bool do_release = false;
        {
            std::unique_lock<std::mutex> lock(op_mu);
            closing = true;
            binding_released = true;
            op_cv.wait(lock, [this] { return in_flight == 0; });
            if (!release_invoked && binding.vtable != nullptr && binding.vtable->release != nullptr) {
                release_invoked = true;
                do_release = true;
            }
        }
        if (do_release) {
            catch_all([&] { binding.vtable->release(&binding); });
            std::lock_guard<std::mutex> lock(op_mu);
            binding = logos_runtime_control_binding_t{nullptr, nullptr};
        }
        std::vector<DoneCallback> tell;
        {
            std::lock_guard<std::mutex> lock(op_mu);
            done = true;
            tell.swap(on_released);
        }
        for (auto& cb : tell) call_released(std::move(cb));
    }

    void when_released(DoneCallback cb) noexcept {
        {
            std::lock_guard<std::mutex> lock(op_mu);
            if (!done) {
                catch_all([&] { on_released.push_back(cb); });
                return;
            }
        }
        call_released(std::move(cb));
    }

    // Not silenced: whoever asked for it waits for it, and it is about nothing that was made over the binding.
    void call_released(DoneCallback cb) const noexcept {
        catch_all([&] {
            auto run = [core = core, cb = std::move(cb)] {
                if (instance_failed(core) || (core != nullptr && core->module_gone.load(std::memory_order_acquire))) return;
                if (!catch_all([&] { cb(); }) && core != nullptr) {
                    core->mark_failed_and_report("remote_released", /*deferred=*/true);
                }
            };
            Executor* const ex = core != nullptr ? core->resume_executor_ensure_started() : resume_exec;
            if (ex != nullptr) {
                (void)ex->post(Closure(std::move(run)));
            } else if (core == nullptr) {
                run();
            }
        });
    }

    // The rest of the release on the service thread. A teardown refuses the post: destroy's sweep does it then.
    void release_later() noexcept {
        catch_all([&] {
            // `connect_remote` waits for it. It ends with the task, also when that never runs.
            struct Finishing {
                std::shared_ptr<ReleaseSet> set;
                explicit Finishing(std::shared_ptr<ReleaseSet> s) noexcept : set(std::move(s)) {
                    set->remote_release_began();
                }
                Finishing(const Finishing&) = delete;
                Finishing& operator=(const Finishing&) = delete;
                ~Finishing() { set->remote_release_over(); }
            };
            Closure task([going = std::make_shared<Finishing>(release_set), eid = release_entry_id] {
                going->set->release_one(eid);
            });
            if (handoff_exec != nullptr) {
                (void)handoff_exec->post(std::move(task));
            } else if (const auto own = fallback_handoff.lock()) {
                (void)own->post(std::move(task));
            }
        });
    }
};

struct RemoteRcReleaseEntry final : ReleaseEntry {
    std::shared_ptr<RemoteRcShared> remote;
    explicit RemoteRcReleaseEntry(std::shared_ptr<RemoteRcShared> r) noexcept : remote(std::move(r)) {}
    void release_now() noexcept override {
        if (remote) remote->release_now();
    }
};

inline bool remote_rc_enter_op(RemoteRcShared& r, bool allow_during_closing) noexcept {
    return r.enter_op(allow_during_closing);
}
inline void remote_rc_leave_op(RemoteRcShared& r) noexcept { r.leave_op(); }
inline std::uint64_t remote_rc_id_of(const RemoteRcShared& r) noexcept { return r.id; }
inline bool remote_rc_is_live(const RemoteRcShared& r) noexcept { return r.is_live(); }

}  // namespace detail

inline RemoteRuntimeControl& RemoteRuntimeControl::operator=(RemoteRuntimeControl&& o) noexcept {
    if (this != &o) {
        drop();
        shared_ = std::move(o.shared_);
    }
    return *this;
}

inline RemoteRuntimeControl::~RemoteRuntimeControl() { drop(); }

inline void RemoteRuntimeControl::release() noexcept {
    if (!shared_) return;
    if (shared_->may_wait_here()) {
        (void)shared_->begin(/*loud=*/true);
        if (shared_->release_entry_id != 0) shared_->release_set->release_and_wait(shared_->release_entry_id);
        return;
    }
    if (shared_->begin(/*loud=*/false)) {
        const bool confined = shared_->core != nullptr && shared_->core->confined;
        std::fprintf(stderr,
                     "logos-sdk-cpp: a remote Runtime Control binding was released on a thread that cannot wait, so its "
                     "leases and subscriptions end without their end callbacks%s; use release_async there\n",
                     confined ? "" : ", and a handler may still run on another thread");
    }
    shared_->release_later();
}

inline void RemoteRuntimeControl::release_async(DoneCallback on_released) noexcept {
    if (!shared_) {
        if (on_released) catch_all([&] { on_released(); });
        return;
    }
    (void)shared_->begin(/*loud=*/true);
    if (on_released) shared_->when_released(std::move(on_released));
    shared_->release_later();
}

inline void RemoteRuntimeControl::drop() noexcept {
    if (!shared_) return;
    (void)shared_->begin(/*loud=*/false);
    if (!shared_->may_wait_here()) {
        shared_->release_later();
    } else if (shared_->release_entry_id != 0) {
        shared_->release_set->release_and_wait(shared_->release_entry_id);
    }
}

inline const RouteSet& RemoteRuntimeControl::route_set() const noexcept {
    static const RouteSet kEmpty{};
    return shared_ ? shared_->child_routes : kEmpty;
}

inline RemoteRuntimeControl::operator bool() const noexcept {
    return shared_ != nullptr && shared_->is_live();
}

namespace detail {
// [IMPL] Whether the endpoint asks for Open Admission: its `admission` is absent for Mutual Runtime Enrollment
// [SPEC RUNTIME l.2818]. Bytes that do not decode ask for nothing; the Runtime refuses them.
inline bool asks_admission(std::span<const std::uint8_t> endpoint_cbor) {
    const auto v = cbor::decode(endpoint_cbor);
    return v.has_value() && v->find("admission") != nullptr;
}
}  // namespace detail

inline Result<RemoteRuntimeControl> RouteSet::connect_remote(
    std::span<const std::uint8_t> endpoint_cbor, const std::array<std::uint8_t, 32>& expected_contract_root) const {
    const std::shared_ptr<State> state = state_;
    if (!state || state->rc == nullptr) {
        return unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is unavailable"));
    }
    if (is_non_blocking_thread()) {
        return unexpected(Failure(ErrorCode::NotReady, "blocking Runtime Control call on non-blocking thread"));
    }
    if (endpoint_cbor.empty()) {
        return unexpected(Failure(ErrorCode::InvalidParams, "connect_remote: empty endpoint_cbor"));
    }
    // [ROUTE-LEASE R11, IMPL] Else it would get the admission that a release in the background is about to give up.
    state->release_set->wait_remote_releases(kRemoteReleaseWait);
    const detail::InstanceCore::BindingUse use(state->core);
    if (!use) return unexpected(use.refusal());
    const detail::RemoteBindingUse ruse(state->remote_rc, state->is_remote);
    if (!ruse) return unexpected(ruse.refusal());
    if (auto chk = abi_check::check_runtime_control(state->rc); !chk) return unexpected(std::move(chk).error());
    logos_runtime_control_binding_t out_binding{nullptr, nullptr};
    const logos_result_t r = state->rc->vtable->connect_remote(
        state->rc, endpoint_cbor.data(), endpoint_cbor.size(), expected_contract_root.data(), &out_binding);
    auto st = abi_check::read_status(r);
    if (!st) {
        if (out_binding.vtable != nullptr || out_binding.state != nullptr) {
            return unexpected(module_error("connect_remote failure wrote outputs"));
        }
        return unexpected(std::move(st).error());
    }
    if (auto out_chk = abi_check::check_runtime_control(&out_binding, expected_contract_root); !out_chk) {
        // [SPEC INTERFACE §5.2] Do not call any operation through a rejected vtable, including release.
        return unexpected(std::move(out_chk).error());
    }
    bool registered = false;
    const detail::AtEnd release_on_throw([&]() noexcept {
        if (!registered && out_binding.vtable != nullptr && out_binding.vtable->release != nullptr) {
            catch_all([&] { out_binding.vtable->release(&out_binding); });
        }
    });
    auto remote = std::make_shared<detail::RemoteRcShared>();
    remote->binding = out_binding;
    remote->open_admission = detail::asks_admission(endpoint_cbor);
    remote->release_set = state->release_set;
    remote->handoff_exec = state->effective_handoff_exec();
    if (remote->handoff_exec == nullptr) {
        remote->fallback_handoff = state->ensure_raw_handoff();
    }
    remote->resume_exec = state->resume_exec;
    remote->core = state->core;
    remote->child_routes = make_remote_child(&remote->binding, state->release_set, state->handoff_exec,
                                             state->resume_exec, state->core, remote, remote->id, remote->silent);
    remote->release_entry_id = state->release_set->alloc_id();
    state->release_set->insert_with_id(remote->release_entry_id, std::make_shared<detail::RemoteRcReleaseEntry>(remote),
                                       kReleasePhaseRemoteRc);
    registered = true;
    return RemoteRuntimeControl(std::move(remote));
}

// --- Route leases (logos-sdk-common docs/ROUTE-LEASE.md) -----------------------------------------

namespace detail {

// The lease whose replacement hook this thread runs (ROUTE-LEASE R6).
inline thread_local const void* g_in_lease_hook = nullptr;

// [ROUTE-LEASE R6] A subscription made through a lease: its part on the newest handle that took it, and how to make one
// on another handle. `LeaseShared::carry_one` moves it; the consumer's `Subscription` holds it.
struct CarriedSub {
    // The part on a handle; `held`: it delivers nothing before it has what the part before it had left.
    std::function<Result<Subscription>(const Route&, EndCallback, bool held)> make;
    mutable std::mutex mu;
    Subscription current;  // the part on the handle `on`
    std::uint64_t on = 0;  // that handle's SDK identifier
    bool over = false;     // it has ended, whoever ended it: carried no more, and its end is told by who set this
    bool leaving = false;  // the consumer's `unsubscribe` runs, and may be refused
    int refused = 0;       // the refusals in a row of a part on another handle
    std::uint64_t refused_at = 0;  // the first of them (monotonic)
    EndCallback on_end;    // the consumer's, for the subscription's own end and the lease's
};

inline logos_subscription_id_t carried_id(const CarriedSub& c) noexcept {
    std::lock_guard<std::mutex> lock(c.mu);
    return c.current.id();
}

// Ends the part on the current handle, and the carrying. A refusal changes nothing, as `Subscription::unsubscribe`'s.
inline Result<void> carried_unsubscribe(CarriedSub& c) noexcept {
    Subscription part;
    {
        std::lock_guard<std::mutex> lock(c.mu);
        if (!c.current) {
            c.over = true;
            return {};
        }
        part = std::move(c.current);
        c.over = true;
        c.leaving = true;
    }
    auto res = part.unsubscribe();
    std::lock_guard<std::mutex> lock(c.mu);
    c.leaving = false;
    if (!res) {
        if (!c.current) {  // nothing was carried meanwhile: as it was
            c.current = std::move(part);
            c.over = false;
        }
    }
    return res;
}

// The consumer's `Subscription` went, or its lease was closed: its part ends, outside the lock, nothing carries it, and
// nobody is told.
inline void carried_end(CarriedSub& c) noexcept {
    Subscription part;
    std::lock_guard<std::mutex> lock(c.mu);
    c.over = true;
    part = std::move(c.current);
    // `part` ends after the lock is released: declared before it.
}

// A prepared Runtime Control call that nobody holds. It is released once it has answered, by `release`, or by the sweep
// of the instance's destroy; `on_answer` goes with it in each case.
struct BackgroundCall {
    std::mutex mu;
    bool over = false;
    std::optional<PreparedCall> call;

    // Cancels a call that has not answered, and waits for an answer that is being given (inside it: later).
    void release() noexcept {
        std::optional<PreparedCall> gone;
        std::lock_guard<std::mutex> lock(mu);
        over = true;
        gone = std::move(call);
        call.reset();
        // `gone` is released after the lock: declared before it.
    }
    bool is_over() noexcept {
        std::lock_guard<std::mutex> lock(mu);
        return over;
    }

    template <class F>
    static Result<std::shared_ptr<BackgroundCall>> start(const std::shared_ptr<RouteSet::State>& set,
                                                         std::string_view method,
                                                         const std::vector<std::uint8_t>& params, F on_answer,
                                                         CallOutlives outlives);
};

// [ROUTE-LEASE R8; G1404] A thread of a lease's own, for one `materialize_route`: that has no asynchronous form, and for
// a transported route it dials before it returns [SPEC RUNTIME l.741]. The instance's release set joins it, so that it
// is over before `_MODULE_destroy` returns, whether or not anybody closed the lease.
struct HelperThreadEntry final : ReleaseEntry {
    std::mutex mu;
    std::thread thread;
    bool released = false;

    template <class F>
    bool start(F&& f) noexcept {
        std::lock_guard<std::mutex> lock(mu);
        if (released) return false;  // destroy's sweep came first
        return catch_all([&] { thread = std::thread(std::forward<F>(f)); });
    }
    ~HelperThreadEntry() override { release_now(); }
    void release_now() noexcept override {
        std::thread t;
        {
            std::lock_guard<std::mutex> lock(mu);
            released = true;
            t = std::move(thread);
        }
        if (!t.joinable()) return;
        if (t.get_id() == std::this_thread::get_id()) {
            t.detach();  // the set itself went with this thread: no instance is left to join it
        } else {
            t.join();
        }
    }
};

// What the answer to a renewal or to an open asks of the lease (ROUTE-LEASE R2, R4).
struct LeasePlan {
    enum class Do : std::uint8_t {
        Keep,  // the handle stays, or there is none to give
        Make,  // a new handle on `route_id`
        Open,  // the route is over: a new one
    };
    Do what = Do::Keep;
    bool renewed = false;                // the Runtime said yes
    bool reopened = false;               // `route_id` is a new route
    bool moves = false;                  // the lease's end moves to `end`
    std::optional<LeaseLimit> end;       // none: no known end
    std::optional<std::uint64_t> revision;  // the session's last `continued`
    bool after_descriptor = false;       // the handle, once made, comes from a `not-continued` with a descriptor
    std::optional<Failure> failure;      // it counts as failed, with this
    std::string route_id;
};

// What a renewal's answer is read against: the lease's handle when the answer came.
struct RenewalContext {
    bool gone = false;              // its end was reported, it refused the call, or there is none
    bool after_descriptor = false;  // it was made after a `not-continued` with a descriptor
    std::optional<std::uint64_t> revision;
    LeaseTime start;  // when the renewal was asked for
    LeaseTime now;
};

// [ROUTE-LEASE R2; G1400] The meaning of a `renew_route` that succeeded. Pure.
inline LeasePlan read_renewal(const RouteRecordSummary& rec, const RenewalContext& at) {
    LeasePlan plan;
    plan.route_id = rec.route_id;
    plan.revision = at.revision;
    plan.after_descriptor = at.after_descriptor;
    // [G1400] `NOT_READY`: the lease has no handle to give, and sent nothing, so the consumer may try again (R7).
    const auto failed = [&plan](std::string_view why) {
        plan.failure = Failure(ErrorCode::NotReady, std::string(why));
        return plan;
    };
    if (rec.state != RouteState::Ready) return failed("renew_route answered a route that is not ready");
    plan.renewed = true;
    if (rec.expires_at.has_value()) plan.end = LeaseLimit::at_wall(*rec.expires_at, at.now);
    if (!rec.session.has_value()) {
        // [SPEC RUNTIME l.3598, l.3633] The same Runtime: applied to the live handles, "without replacing either".
        plan.what = at.gone ? LeasePlan::Do::Make : LeasePlan::Do::Keep;
        plan.moves = true;
        plan.revision.reset();
        plan.after_descriptor = false;
        return plan;
    }
    const RenewalSession& session = *rec.session;
    switch (session.outcome) {
        case RenewalSessionOutcome::Continued: {
            // [SPEC RUNTIME l.3624-3626, l.3651-3654]
            if (at.revision.has_value() && session.revision <= *at.revision) {
                return failed("a renewed session's revision is not newer");
            }
            LeaseLimit end = LeaseLimit::earliest(LeaseLimit::at_wall(session.expires_at, at.now),
                                                  LeaseLimit::after(at.start, session.valid_for_ms));
            if (plan.end.has_value()) end = LeaseLimit::earliest(end, *plan.end);
            if (end.left(at.now) <= 0) return failed("a renewed session is over already");
            plan.what = at.gone ? LeasePlan::Do::Make : LeasePlan::Do::Keep;
            plan.moves = true;
            plan.end = end;
            plan.revision = session.revision;
            plan.after_descriptor = false;
            return plan;
        }
        case RenewalSessionOutcome::NotContinued:
            if (!rec.has_invocation) return failed("the remote session was not continued");
            // [SPEC RUNTIME l.3612-3614] The Runtime answers this as long as an earlier exchange is pending: one new
            // handle after the first such answer, not one after each.
            if (!at.gone && at.after_descriptor) return failed("the remote session was not continued again");
            plan.what = LeasePlan::Do::Make;
            plan.moves = at.gone;  // beside a live handle the new one may be on the old session [SPEC RUNTIME l.743]
            plan.revision.reset();
            plan.after_descriptor = true;
            return plan;
        case RenewalSessionOutcome::Unconfirmed: break;
    }
    return failed("the remote session's continuation is unconfirmed");
}

struct LeaseShared : std::enable_shared_from_this<LeaseShared> {
    using State = RouteSet::State;

    // One replacement, from when `renewing` is set until `settle` clears it. Whoever carries it out holds it: the use
    // that blocks on it, the Runtime Control call's completion, or the helper thread. Should it go before (a throw, a
    // call that was cancelled, an instance that failed), its end abandons it, so nothing waits for it for ever.
    struct Job {
        std::shared_ptr<LeaseShared> lease;
        std::shared_ptr<State> set;
        std::uint64_t serial = 0;
        bool reopen = false;     // an open; else a renewal. Written under the lease's lock
        bool gone = false;       // no handle, its end was reported, or it refused the call of the use that asked
        bool in_handler = false;  // `gone` only by a refusal in a handler of its route (R7). Under the lease's lock
        bool on_demand = false;  // `renew_now`, with a live handle
        std::string route_id;
        std::string key;
        LeaseTime start;
        std::shared_ptr<BackgroundCall> call;  // under the lease's lock
        bool armed = false;

        Job() = default;
        Job(const Job&) = delete;
        Job& operator=(const Job&) = delete;
        ~Job() {
            if (armed) lease->abandon();
        }
    };

    // What the last replacement came to, for the uses that waited for it.
    struct Outcome {
        std::optional<Failure> failure;
        bool renewed = false;
    };

    // What a use needs. `refused`: the SDK identifier of a handle that refused its call.
    struct Need {
        std::optional<std::uint64_t> deadline;
        std::uint64_t refused = 0;
        bool on_demand = false;
        bool in_handler = false;  // `refused` did so because the call was made inside a handler of its route
    };

    // [ROUTE-LEASE R8] A use that is called back: with a handle, or with what a renewal on demand answered.
    struct Waiter {
        Need need;
        LeaseRouteCallback on_route;
        LeaseDoneCallback on_done;
    };
    using Answers = std::vector<std::pair<Waiter, Result<Route>>>;

    // [ROUTE-LEASE R12] What the lease has to tell its consumer, in order, once its own work is done.
    struct Task {
        std::optional<LeaseReplacement> replaced;
        bool hook = true;                                // else only the carried subscriptions
        bool again = false;                              // [G1417] refused ones once more: it may wait
        std::optional<ErrorCode> over;                   // the lease's end
        std::vector<std::shared_ptr<CarriedSub>> ended;  // with it, before the lease's own
    };

    // Set when the lease is made, then only read; the clocks go at the close.
    std::weak_ptr<State> set;
    std::uint64_t set_closes = 0;  // `State::closes` when the lease was made
    std::uint64_t remote_rc_id = 0;
    InstanceCore* core = nullptr;
    Silence silence;
    RouteRequest request;  // cardinality single
    WallClock clock;
    MonotonicClock monotonic;

    std::mutex mu;
    std::condition_variable cv;
    bool closed = false;
    std::optional<ErrorCode> over;     // R11: ended with its remote binding, and what every use answers from then on
    LeaseReplacedCallback on_replaced;  // these two until the close or the end takes them
    EndCallback on_end;

    std::string route_id;
    bool opened = false;                      // `route_id` is a route
    bool route_over = false;                  // a renewal was refused, and its handle was gone (R4)
    std::optional<ErrorCode> route_refusal;   // that refusal
    bool route_closed = false;                // closed by name, by this lease
    bool first_key_used = false;
    Route current;
    bool stale = false;             // `current` is of the route before: the new one's handle could not be made
    bool after_descriptor = false;  // R2: `current` was made after a `not-continued` with a descriptor
    std::optional<std::uint64_t> session_revision;  // of the last `continued` [SPEC RUNTIME l.3653-3654]
    LeaseTerm term;
    bool open_admission = false;  // over a binding under Open Admission (R11)

    bool renewing = false;  // one renewal or open at a time [G348]
    std::weak_ptr<Job> running;
    std::uint64_t started = 0;
    std::uint64_t settled = 0;
    Outcome last;
    std::vector<Waiter> waiters;

    std::deque<Route> retired;  // R5
    std::deque<Task> tasks;
    bool tasks_running = false;
    bool tasks_posted = false;
    std::vector<std::weak_ptr<CarriedSub>> carried;  // R6: the subscriptions made through the lease
    std::optional<std::uint64_t> carry_at;           // one of them is not on `current`: when to try again (monotonic)
    std::uint64_t carry_pause = kLeaseCarryPauseMs;  // the next pause
    std::vector<std::string> to_close;               // R11: routes that whoever comes first closes by their names
    std::size_t closing_calls = 0;                   // those that do, and `close_route` calls in the background
    std::size_t readings = 0;                        // threads in the module's clocks
    std::vector<DoneCallback> closers;               // `close_async`'s, until the last of its work is done

    // [ROUTE-LEASE R3; G1401] A lease that is given a wall clock and no monotonic one uses that for both. Never under
    // `mu`: they are the module's code. [ROUTE-LEASE R12] As its callbacks, so they are read no more once the lease is
    // closed or the author's `destroy()` has run, and a close waits for a reading, then lets go of them.
    LeaseTime now() {
        struct Reading {
            LeaseShared* lease = nullptr;
            ~Reading() {
                if (lease == nullptr) return;
                {
                    std::lock_guard<std::mutex> lock(lease->mu);
                    --lease->readings;
                }
                lease->cv.notify_all();
            }
        } reading;
        {
            std::lock_guard<std::mutex> lock(mu);
            if ((clock || monotonic) && !closed_locked() &&
                (core == nullptr || !core->module_gone.load(std::memory_order_acquire))) {
                ++readings;
                reading.lease = this;
            }
        }
        // They stay while a reading is counted.
        const bool wall = reading.lease != nullptr && clock;
        const bool mono = reading.lease != nullptr && monotonic;
        LeaseTime t;
        t.wall = wall ? clock() : system_wall_clock_ms();
        t.mono = mono ? monotonic() : (wall ? t.wall : system_monotonic_ms());
        return t;
    }
    // After `closed` is set: nothing of the module's clocks runs any more, and what they captured goes, outside `mu`.
    void end_clocks() noexcept {
        WallClock dropped_clock;
        MonotonicClock dropped_monotonic;
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [this] { return readings == 0; });
        dropped_clock = std::exchange(clock, WallClock{});
        dropped_monotonic = std::exchange(monotonic, MonotonicClock{});
    }

    // The route set, unless it was dropped or closed since the lease was made.
    std::shared_ptr<State> live_set() const noexcept {
        std::shared_ptr<State> s = set.lock();
        if (!s || s->closes.load(std::memory_order_acquire) != set_closes) return nullptr;
        return s;
    }
    bool closed_locked() const noexcept { return closed || !live_set(); }
    static Failure closed_failure() { return Failure(ErrorCode::NotReady, "the lease is closed"); }
    static Failure over_failure(ErrorCode code) {
        return Failure(code, "the lease ended with its remote Runtime Control binding");
    }
    static Failure short_failure() {
        return Failure(ErrorCode::NotReady, "no handle of the lease has the deadline left");
    }

    // No callback of the module begins on a failed instance, after its own `destroy()`, or once a remote binding's
    // release has silenced it.
    bool may_call() const noexcept {
        return !instance_failed(core) && !silenced(silence) &&
               (core == nullptr || !core->module_gone.load(std::memory_order_acquire));
    }
    template <class F>
    void call_back(const char* what, F&& f) const noexcept {
        if (!may_call()) return;
        const ActiveRemoteRcCallbackGuard rrc(remote_rc_id);
        if (!catch_all(std::forward<F>(f)) && core != nullptr) core->mark_failed_and_report(what, /*deferred=*/true);
    }

    // Runs `fn` later: on the module thread of a confined instance, else on the instance's service thread (a raw route
    // set's resume executor). False when it never will.
    template <class F>
    bool post(F&& fn) noexcept {
        bool ok = false;
        catch_all([&] {
            Closure c(std::forward<F>(fn));
            if (core != nullptr) {
                if (Executor* ex = core->resume_executor_ensure_started()) ok = ex->post(std::move(c));
                return;
            }
            const std::shared_ptr<State> s = set.lock();
            if (!s) return;
            if (Executor* ex = s->effective_resume_exec()) {
                ok = ex->post(std::move(c));
            } else if (const auto own = s->ensure_raw_handoff()) {
                ok = own->post(std::move(c));
            }
        });
        return ok;
    }

    // --- What the lease holds -----------------------------------------------------------------------

    // A call may use the current handle: it is the route's, its end was not reported, and it is not `refused`.
    bool has_handle_locked(std::uint64_t refused) const noexcept {
        return current && !stale && !route_over && current.route_id() != refused && !current.end_reason().has_value();
    }
    // As far as the lease knows it lives, too.
    bool lives_locked(std::uint64_t refused, const LeaseTime& t) const noexcept {
        return has_handle_locked(refused) && term.left(t) > 0;
    }

    // What every use of the lease answers once it is over or closed; none while it is neither.
    std::optional<Failure> refusal_locked() {
        if (over.has_value()) return over_failure(*over);
        const std::shared_ptr<State> s = closed ? nullptr : live_set();
        if (!s) return closed_failure();
        if (release_has_begun(*s)) return over_failure(ErrorCode::NotReady);
        return std::nullopt;
    }
    // The release of the set's remote binding, which will come to this lease.
    static bool release_has_begun(const State& s) noexcept {
        if (!s.is_remote) return false;
        const auto remote = s.remote_rc.lock();
        return !remote || !remote->is_live();
    }

    // [ROUTE-LEASE R11; G1403] The lease is over: its consumer is told, and nothing is asked of the Runtime again.
    void end_locked(ErrorCode code) {
        over = code;
        tell_end_locked(code);
        if (current) retired.push_back(std::exchange(current, Route{}));
    }
    void tell_end_locked(ErrorCode code) {
        Task end;
        end.over = code;
        for (const auto& w : carried) {
            if (auto c = w.lock()) end.ended.push_back(std::move(c));
        }
        carried.clear();
        tasks.push_back(std::move(end));
    }

    // --- One replacement ----------------------------------------------------------------------------

    // [ROUTE-LEASE R4; G339] The first open has the request's key (a fresh one when it has none), every later open and
    // every renewal a fresh one [SPEC RUNTIME l.3320-3330].
    void aim_locked(Job& job, bool reopen) {
        job.reopen = reopen;
        job.key = reopen && !first_key_used && !request.request_key.empty() ? request.request_key
                                                                           : RouteSet::fresh_request_key();
        if (reopen) first_key_used = true;
    }

    std::shared_ptr<Job> begin_locked(const Need& need, const LeaseTime& t) {
        auto job = std::make_shared<Job>();
        job->lease = shared_from_this();
        job->set = live_set();
        job->gone = !has_handle_locked(need.refused);
        job->in_handler = need.in_handler && has_handle_locked(0);
        job->on_demand = need.on_demand && lives_locked(need.refused, t);
        job->route_id = route_id;
        job->start = t;
        aim_locked(*job, !opened || route_over);
        running = job;
        job->serial = ++started;
        renewing = true;
        job->armed = true;
        return job;
    }

    // A use whose call the Runtime refused on the current handle waits for a renewal that a call in a handler began:
    // from now on a refused renewal re-opens (R4).
    void join_locked(const Need& need) {
        if (need.refused == 0 || need.in_handler || current.route_id() != need.refused) return;
        if (const auto job = running.lock()) job->in_handler = false;
    }

    std::vector<std::uint8_t> request_bytes(const Job& job) const {
        if (!job.reopen) return encode_renew_route_request(job.route_id, job.key);
        RouteRequest req = request;
        req.cardinality = RouteCardinality::Single;
        req.request_key = job.key;
        return encode_establish_route_request(req);
    }
    static std::string_view method_of(const Job& job) noexcept {
        return job.reopen ? "establish_route" : "renew_route";
    }

    // The answer to the job's Runtime Control call. After `Do::Open` the job is the open. Not `asked`: this SDK refused
    // the call itself.
    LeasePlan read_answer(Job& job, Result<std::vector<std::uint8_t>> raw, const LeaseTime& t, bool asked = true) {
        LeasePlan plan = job.reopen ? read_open(std::move(raw), t) : LeasePlan{};
        Result<RouteRecordSummary> rec = unexpected(Failure(ErrorCode::Module));
        if (!job.reopen) rec = raw ? parse_renew_response(*raw) : unexpected(std::move(raw).error());
        std::lock_guard<std::mutex> lock(mu);
        const bool dead = closed_locked() || over.has_value();
        if (!job.reopen) {
            // The handle may have ended since the renewal was asked for.
            const bool gone = job.gone || !has_handle_locked(0);
            if (rec) {
                plan = read_renewal(*rec, RenewalContext{gone, after_descriptor, session_revision, job.start, t});
                plan.route_id = job.route_id;
            } else {
                plan.failure = std::move(rec).error();
                const ErrorCode code = plan.failure->code;
                // [ROUTE-LEASE R4; G1408; SPEC RUNTIME l.2850] A refusal alone does not say that the route ended, and
                // one of this SDK's own says nothing of the route.
                const bool refused = asked && (code == ErrorCode::NotAuthorised || code == ErrorCode::NotReady);
                // [ROUTE-LEASE R7] Nor does a call that this SDK refused in a handler of the route: that handle lives.
                const bool ended = job.in_handler ? !has_handle_locked(0) : gone;
                if (refused && !dead && (ended || term.left(t) <= 0)) {
                    route_over = true;
                    route_refusal = code;
                    aim_locked(job, /*reopen=*/true);
                    plan.what = LeasePlan::Do::Open;
                }
            }
        }
        if (dead && plan.what == LeasePlan::Do::Make) {
            plan.what = LeasePlan::Do::Keep;
            plan.failure = closed_failure();
        }
        return plan;
    }

    static LeasePlan read_open(Result<std::vector<std::uint8_t>> raw, const LeaseTime& t) {
        LeasePlan plan;
        auto opened = raw ? parse_establish_response(*raw)
                          : Result<EstablishedRoutes>(unexpected(std::move(raw).error()));
        if (!opened) {
            plan.failure = std::move(opened).error();
        } else if (opened->records.size() != 1) {
            plan.failure = module_error("establish_route answered " + std::to_string(opened->records.size()) +
                                        " routes to a single one");
        } else {
            RouteRecordSummary& rec = opened->records.front();
            plan.what = LeasePlan::Do::Make;
            plan.renewed = true;
            plan.reopened = true;
            plan.moves = true;
            if (rec.expires_at.has_value()) plan.end = LeaseLimit::at_wall(*rec.expires_at, t);
            plan.route_id = std::move(rec.route_id);
        }
        return plan;
    }

    Result<Route> make_handle(const Job& job, const LeasePlan& plan) const {
        return RouteSet::materialize_in_checked(job.set, set_closes, nullptr, plan.route_id, request.contract_root,
                                                request.schema_cbor, {}, {});
    }

    // The whole replacement on this thread, with blocking calls.
    void run_blocking(const std::shared_ptr<Job>& job) {
        for (;;) {
            bool asked = false;
            auto raw = RouteSet::call_rc_raw_in(job->set, method_of(*job), request_bytes(*job),
                                                /*sensitive_resp=*/false, /*during_closing=*/false, &asked);
            LeasePlan plan = read_answer(*job, std::move(raw), now(), asked);
            if (plan.what == LeasePlan::Do::Open) continue;
            std::optional<Result<Route>> made;
            if (plan.what == LeasePlan::Do::Make) made.emplace(make_handle(*job, plan));
            settle(*job, std::move(plan), std::move(made), /*here=*/true);
            return;
        }
    }

    // [ROUTE-LEASE R8] The same as a prepared Runtime Control call, whose answer comes on a thread of the Runtime's, or
    // before this returns.
    void run_async(const std::shared_ptr<Job>& job) {
        auto call = BackgroundCall::start(
            job->set, method_of(*job), request_bytes(*job),
            [job](Result<std::vector<std::uint8_t>> raw) { job->lease->on_answer(job, std::move(raw)); },
            job->reopen ? CallOutlives::SetClose : CallOutlives::Nothing);
        if (!call) {
            // Not asked: a failure of the renewal, and no refusal by the Runtime.
            LeasePlan plan;
            plan.failure = std::move(call).error();
            settle(*job, std::move(plan), std::nullopt, /*here=*/false);
            return;
        }
        std::lock_guard<std::mutex> lock(mu);
        // A completion that ran already may have begun the open, which is the job's call now.
        if (job->armed && !(*call)->is_over()) job->call = *call;
    }

    void on_answer(const std::shared_ptr<Job>& job, Result<std::vector<std::uint8_t>> raw) {
        LeasePlan plan = read_answer(*job, std::move(raw), now());
        switch (plan.what) {
            case LeasePlan::Do::Open: run_async(job); return;
            case LeasePlan::Do::Make: make_on_helper(job, std::move(plan)); return;
            case LeasePlan::Do::Keep: settle(*job, std::move(plan), std::nullopt, /*here=*/false); return;
        }
    }

    // [ROUTE-LEASE R8; G1404] The handle on a thread of the lease's own. No thread: `NOT_READY`, and never this thread
    // instead, which may be the module's.
    void make_on_helper(const std::shared_ptr<Job>& job, LeasePlan plan) {
        const std::shared_ptr<ReleaseSet> releases = job->set->release_set;
        const std::uint64_t id = ReleaseSet::alloc_id();
        Executor* const joiner = job->set->effective_handoff_exec();
        auto entry = std::make_shared<HelperThreadEntry>();
        releases->insert_with_id(id, entry, kReleasePhaseHelper);
        const bool started_it = entry->start([held = job, plan, releases, id, joiner]() mutable {
            const GuardedScope guarded;
            const InOperation here;
            {
                const std::shared_ptr<Job> own = std::move(held);  // the lease's and the set's last use here
                catch_all([&] {
                    auto made = own->lease->make_handle(*own, plan);
                    own->lease->settle(*own, std::move(plan), std::move(made), /*here=*/false);
                });
            }
            // Refused (teardown), or a raw route set without an executor: it stays for the release set's end.
            if (joiner != nullptr) (void)joiner->post(Closure([releases, id] { releases->release_one(id); }));
        });
        if (started_it) return;
        releases->release_one(id);
        plan.what = LeasePlan::Do::Keep;
        plan.failure = Failure(ErrorCode::NotReady, "no thread for the lease's new handle");
        settle(*job, std::move(plan), std::nullopt, /*here=*/false);
    }

    // The end of a replacement, in either form: what it changed, then the waiting uses, then what there is to tell.
    // `here`: a use blocks on it on this thread; else this is a completion or the helper thread, on which nothing of
    // the module runs (R12).
    void settle(Job& job, LeasePlan plan, std::optional<Result<Route>> made, bool here) {
        const LeaseTime t = now();
        std::vector<Route> drop;
        Answers answers;
        std::vector<Waiter> unanswered;
        std::vector<DoneCallback> done;
        {
            std::lock_guard<std::mutex> lock(mu);
            job.armed = false;
            job.call.reset();
            running.reset();
            renewing = false;
            settled = job.serial;
            const AtEnd wake([this]() noexcept { cv.notify_all(); });  // also when something below throws
            if (made.has_value() && !*made) {
                plan.failure = std::move(*made).error();
                made.reset();
            }
            if (closed_locked() || over.has_value()) {
                if (made.has_value()) drop.push_back(std::move(**made));
                if (plan.reopened) {
                    // Nobody else knows this route. A lease that is not closed yet closes it by its name later.
                    if (closed) {
                        catch_all([&] { to_close.push_back(std::move(plan.route_id)); });
                    } else {
                        route_id = std::move(plan.route_id);
                        opened = true;
                        route_closed = false;
                    }
                }
                last = Outcome{over.has_value() ? over_failure(*over) : closed_failure(), false};
            } else {
                apply_locked(job, plan, std::move(made), t);
            }
            if (closed_locked() && !over.has_value()) {
                unanswered.swap(waiters);  // a closed lease calls back no more
            } else {
                for (auto& w : waiters) {
                    Result<Route> r = waiter_answer_locked(w.need, t);
                    answers.emplace_back(std::move(w), std::move(r));
                }
                waiters.clear();
            }
            done = take_closers_locked();
        }
        // [ROUTE-LEASE R12] The tasks before the waiting uses, so that a hook comes first where it can.
        dispatch(here);
        deliver(std::move(answers));
        release_routes(drop);
        pause_for_test("settled");
        close_routes(job.set, /*may_block=*/here);
        tell_closed(std::move(done));
        sweep();
    }

    // [ROUTE-LEASE R2, R4] Takes what the replacement gave, in a lease that goes on.
    void apply_locked(const Job& job, LeasePlan& plan, std::optional<Result<Route>> made, const LeaseTime& t) {
        last = Outcome{plan.failure, plan.renewed};
        const bool fresh = made.has_value();
        if (plan.reopened) {
            route_id = plan.route_id;
            opened = true;
            route_closed = false;
            route_over = false;
            route_refusal.reset();
            stale = !fresh;  // the route is open: the next use renews it, and tries for a handle again
        }
        bool gained = false;
        if (!plan.failure.has_value()) {
            session_revision = plan.revision;
            after_descriptor = plan.after_descriptor;
            if (plan.moves) gained = term.take(plan.end, t, fresh);
        }
        if (fresh) {
            Route old = std::exchange(current, std::move(**made));
            stale = false;
            if (old) {
                retired.push_back(old);
                Task task;
                task.replaced.emplace(LeaseReplacement{std::move(old), current, plan.reopened});
                tasks.push_back(std::move(task));
            }
        }
        // [G1402, G1411] A renewal on demand begins no pause, and only a gain ends one.
        if (gained) {
            term.paused = false;
        } else if (!job.on_demand) {
            term.pause(t, plan.failure.has_value());
        }
        // [ROUTE-LEASE R11; SPEC RUNTIME l.2850, l.3009] Both refused, and the handle's end reported: an admission that
        // ends closes its sessions. The two refusals alone prove nothing.
        if (open_admission && job.reopen && !plan.renewed && plan.failure.has_value() &&
            plan.failure->code == ErrorCode::NotAuthorised && route_refusal == ErrorCode::NotAuthorised && current &&
            current.end_reason().has_value()) {
            end_locked(ErrorCode::NotAuthorised);
        }
    }

    // A replacement that ended before `settle`: whoever waits for it gets a failure.
    void abandon() noexcept {
        Answers answers;
        std::vector<Waiter> unanswered;
        std::vector<DoneCallback> done;
        {
            std::lock_guard<std::mutex> lock(mu);
            renewing = false;
            settled = started;
            catch_all([&] {
                last = Outcome{module_error("the lease's renewal or open did not end"), false};
                if (!closed_locked()) {
                    for (auto& w : waiters) answers.emplace_back(std::move(w), Result<Route>(unexpected(*last.failure)));
                    waiters.clear();
                }
                done = take_closers_locked();
            });
            unanswered.swap(waiters);
        }
        cv.notify_all();
        deliver(std::move(answers));
        tell_closed(std::move(done));
    }

    // --- The uses -----------------------------------------------------------------------------------

    // [ROUTE-LEASE R2] For a use that waited for a replacement, or ran it: the handle, whatever it has left, since no
    // better one exists; after a failure the handle while it has the deadline left, else the failure.
    Result<Route> after_locked(const Need& need, const LeaseTime& t, std::optional<Failure>* renewal) const {
        const bool alive = has_handle_locked(need.refused);
        if (need.on_demand && last.renewed && alive) return current;
        if (last.failure.has_value()) {
            if (need.on_demand || !alive || !term.fits(t, need.deadline)) return unexpected(*last.failure);
            if (renewal != nullptr) *renewal = *last.failure;
            return current;
        }
        if (alive) return current;
        return unexpected(Failure(ErrorCode::NotReady, "the lease has no usable handle"));
    }
    // [ROUTE-LEASE R8] For one that is called back: never a handle with less than its deadline left.
    Result<Route> waiter_answer_locked(const Need& need, const LeaseTime& t) const {
        if (over.has_value()) return unexpected(over_failure(*over));
        if (!need.on_demand && !last.failure.has_value() && !(lives_locked(0, t) && term.fits(t, need.deadline))) {
            return unexpected(short_failure());
        }
        return after_locked(need, t, nullptr);
    }

    // [ROUTE-LEASE R6] Inside the hook: the new handle, and no renewal.
    Result<Route> in_hook() {
        std::lock_guard<std::mutex> lock(mu);
        if (over.has_value()) return unexpected(over_failure(*over));
        if (closed_locked()) return unexpected(closed_failure());
        if (!current) return unexpected(Failure(ErrorCode::NotReady, "the lease has no handle"));
        return current;
    }

    // [ROUTE-LEASE R2, R4, R7] A handle for the use. It blocks on a renewal or an open where the thread may. A renewal
    // that failed behind a handle that still fits goes to `renewal`.
    Result<Route> acquire(const Need& need, std::optional<Failure>* renewal = nullptr) {
        if (g_in_lease_hook == this) return in_hook();
        if (is_non_blocking_thread()) return acquire_here(need, nullptr);
        std::uint64_t waited_for = 0;  // the replacement that this use waited for or ran
        bool ran = false;
        for (;;) {
            const LeaseTime t = now();
            std::shared_ptr<Job> job;
            std::optional<Result<Route>> out;
            {
                std::unique_lock<std::mutex> lock(mu);
                if (auto refusal = refusal_locked()) {
                    out.emplace(unexpected(std::move(*refusal)));
                } else if (waited_for != 0 && settled >= waited_for) {
                    // One that waited for another's renewal may still have only the handle that refused its call.
                    if (ran || last.failure.has_value() || need.refused == 0 || current.route_id() != need.refused) {
                        out.emplace(after_locked(need, t, renewal));
                    } else {
                        waited_for = 0;
                    }
                }
                if (!out.has_value() && renewing) {
                    join_locked(need);
                    // [G348] Rather than take a handle that may end first.
                    waited_for = started;
                    cv.wait(lock, [&] { return settled >= waited_for || closed || over.has_value(); });
                    continue;
                }
                if (!out.has_value()) {
                    const bool lives = lives_locked(need.refused, t);
                    if (lives && !need.on_demand && term.next(t, need.deadline) != LeaseStep::Renew) {
                        out.emplace(current);
                    } else {
                        job = begin_locked(need, t);
                    }
                }
            }
            if (out.has_value()) {
                carry_if_due(t);
                dispatch(/*here=*/true);
                sweep();
                return std::move(*out);
            }
            run_blocking(job);
            waited_for = job->serial;
            ran = true;
        }
    }

    // [ROUTE-LEASE R8] On a thread that no blocking call may hold: the current handle while it has the deadline left,
    // with the renewal or the open begun in the background when due; `NOT_READY` meanwhile. With a `waiter` that is not
    // answered at once the use gets nothing here, and the waiter is called back.
    Result<Route> acquire_here(const Need& need, Waiter* waiter, bool* waits = nullptr) {
        const LeaseTime t = now();
        std::shared_ptr<Job> job;
        Result<Route> out = unexpected(Failure(ErrorCode::NotReady, "the lease is renewing its route"));
        {
            std::lock_guard<std::mutex> lock(mu);
            if (auto refusal = refusal_locked()) {
                out = unexpected(std::move(*refusal));
            } else {
                const bool lives = lives_locked(need.refused, t);
                const LeaseStep step = lives && !need.on_demand ? term.next(t, need.deadline) : LeaseStep::Renew;
                if (step == LeaseStep::Renew && !renewing) {
                    job = begin_locked(need, t);
                } else if (renewing) {
                    join_locked(need);
                }
                if (lives && !need.on_demand && term.fits(t, need.deadline)) {
                    out = current;
                } else if (waiter != nullptr && renewing) {
                    waiters.push_back(std::move(*waiter));
                    *waits = true;
                } else if (step == LeaseStep::Short) {
                    out = unexpected(short_failure());
                }
            }
        }
        carry_if_due(t);
        dispatch(/*here=*/true);
        sweep();
        if (job) run_async(job);
        return out;
    }

    void route_async(std::optional<std::uint64_t> deadline, LeaseRouteCallback cb) {
        if (!cb) return;
        const Need need{deadline, 0, false};
        if (g_in_lease_hook == this || !is_non_blocking_thread()) {
            answer(Waiter{need, std::move(cb), {}}, acquire(need));
            return;
        }
        bool waits = false;
        Waiter w{need, cb, {}};
        auto r = acquire_here(need, &w, &waits);
        if (!waits) answer(w, std::move(r));
    }

    Result<void> renew_if_due() {
        if (is_non_blocking_thread() && g_in_lease_hook != this) return begin_here(Need{});
        std::optional<Failure> renewal;
        auto r = acquire(Need{}, &renewal);
        if (!r) return unexpected(std::move(r).error());
        if (renewal.has_value()) return unexpected(std::move(*renewal));
        return {};
    }

    // [ROUTE-LEASE R2; G1411]
    Result<void> renew_now() {
        const Need need{std::nullopt, 0, true};
        if (is_non_blocking_thread() && g_in_lease_hook != this) return begin_here(need);
        auto r = acquire(need);
        if (!r) return unexpected(std::move(r).error());
        return {};
    }
    void renew_now_async(LeaseDoneCallback cb) {
        if (!cb) return;
        const Need need{std::nullopt, 0, true};
        Waiter w{need, {}, std::move(cb)};
        if (g_in_lease_hook == this || !is_non_blocking_thread()) {
            answer(w, acquire(need));
            return;
        }
        const Waiter kept = w;
        bool waits = false;
        auto r = acquire_here(need, &w, &waits);
        if (!waits) answer(kept, std::move(r));
    }

    // Begins a renewal in the background when one is needed; only a lease that is over or closed refuses.
    Result<void> begin_here(const Need& need) {
        (void)acquire_here(need, nullptr);
        std::lock_guard<std::mutex> lock(mu);
        if (over.has_value()) return unexpected(over_failure(*over));
        if (closed_locked()) return unexpected(closed_failure());
        return {};
    }

    std::optional<Failure> renewal_failure() {
        std::lock_guard<std::mutex> lock(mu);
        if (auto refused = refusal_locked()) return refused;
        return last.failure;
    }

    // [ROUTE-LEASE R2; G1411] What is left of the current handle; none when there is no live one.
    std::optional<std::uint64_t> left_ms() {
        const LeaseTime t = now();
        std::lock_guard<std::mutex> lock(mu);
        if (over.has_value() || closed_locked() || !lives_locked(0, t)) return std::nullopt;
        const std::int64_t l = term.left(t);
        return l == kNoLeaseEnd ? (std::numeric_limits<std::uint64_t>::max)() : static_cast<std::uint64_t>(l);
    }

    void answer(const Waiter& w, Result<Route> r) const noexcept {
        call_back("lease_route", [&] {
            if (w.on_route) {
                w.on_route(std::move(r));
            } else if (w.on_done) {
                w.on_done(r ? Result<void>{} : Result<void>(unexpected(std::move(r).error())));
            }
        });
    }
    // [ROUTE-LEASE R8] The waiting callbacks, where the module's code runs. A lease closed meanwhile calls none.
    void deliver(Answers answers) noexcept {
        if (answers.empty()) return;
        catch_all([&] {
            auto box = std::make_shared<Answers>(std::move(answers));
            (void)post([self = shared_from_this(), box] {
                for (auto& a : *box) {
                    {
                        std::lock_guard<std::mutex> lock(self->mu);
                        if (self->closed) return;
                    }
                    self->answer(a.first, std::move(a.second));
                }
            });
        });
    }

    // --- The replaced handles (R5) --------------------------------------------------------------------

    // [ROUTE-LEASE R5] The replaced handles to release now: each that ended and is idle, then, past `kLeaseRetiredKept`
    // that have not ended, the oldest idle one. A call in flight is never cancelled by it, and no event is dropped.
    // Not before the consumer was told of the replacement: what it has on the old handle is still to be moved.
    std::vector<Route> sweep_locked() noexcept {
        std::vector<Route> out;
        if (!tasks.empty() || tasks_running) return out;
        catch_all([&] {
            for (auto it = retired.begin(); it != retired.end();) {
                if (it->end_reason().has_value() && it->is_idle()) {
                    out.push_back(std::move(*it));
                    it = retired.erase(it);
                } else {
                    ++it;
                }
            }
            const auto unended = [](const Route& r) { return !r.end_reason().has_value(); };
            auto live = static_cast<std::size_t>(std::count_if(retired.begin(), retired.end(), unended));
            while (live > kLeaseRetiredKept) {
                auto it = std::find_if(retired.begin(), retired.end(),
                                       [&](const Route& r) { return unended(r) && r.is_idle(); });
                if (it == retired.end()) break;
                out.push_back(std::move(*it));
                retired.erase(it);
                --live;
            }
        });
        return out;
    }
    void sweep() noexcept {
        std::vector<Route> drop;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (retired.empty()) return;
            drop = sweep_locked();
        }
        release_routes(drop);
    }

    // Outside `mu`: the set holds them no more either. One whose release was handed off, since this is a callback of it,
    // stays the set's until then: the set's close waits for it, and so does the release of a remote binding (R11).
    void release_routes(std::vector<Route>& routes) const noexcept {
        if (routes.empty()) return;
        const std::shared_ptr<State> s = set.lock();
        for (Route& r : routes) {
            const std::uint64_t id = r.route_id();
            r.release();
            if (!s) continue;
            if (!s->release_set->lookup(id)) {
                s->forget(id);
            } else if (Executor* const ex = s->effective_handoff_exec()) {  // behind the release, on the same thread
                catch_all([&] {
                    (void)ex->post(Closure([w = std::weak_ptr<State>(s), id] {
                        const auto held = w.lock();
                        if (held && !held->release_set->lookup(id)) held->forget(id);
                    }));
                });
            }
        }
        routes.clear();
    }

    // --- What the consumer is told (R6, R11, R12) -----------------------------------------------------

    // [ROUTE-LEASE R12] Has the tasks run: on the module thread, as a task of its own, in a confined instance; else on
    // this thread, when a use waits `here` and no callback or handler of a route is below it on the stack; else on the
    // service thread.
    void dispatch(bool here) noexcept {
        const bool confined = core != nullptr && core->confined;
        const bool now_here = here && !confined && ActiveCompletionGuard::top == nullptr &&
                              ActiveRouteHandlerGuard::top == nullptr && OnHandleGuard::top == nullptr;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (tasks.empty() || tasks_running || (tasks_posted && !now_here)) return;
        }
        if (now_here) return run_tasks(/*may_try=*/!is_non_blocking_thread());
        post_tasks();
    }

    // As a task of its own on the module thread or the service thread. When that takes none, the next use asks again.
    void post_tasks() noexcept {
        const auto set_posted = [this](bool to) {
            std::lock_guard<std::mutex> lock(mu);
            return std::exchange(tasks_posted, to);
        };
        if (set_posted(true)) return;
        const bool ok = post([self = shared_from_this()] {
            {
                std::lock_guard<std::mutex> lock(self->mu);
                self->tasks_posted = false;
            }
            self->run_tasks(/*may_try=*/true);
        });
        if (!ok) (void)set_posted(false);
    }

    // One at a time, in their order, never under `mu`. A thread that finds another one running them leaves its own to
    // it. A close stops the rest. [ROUTE-LEASE R6, R8; G1417] A use on a thread that may not block makes no try of a
    // refused resubscription, whoever has queued it: that one and the rest are left to a task of their own.
    void run_tasks(bool may_try) noexcept {
        {
            std::lock_guard<std::mutex> lock(mu);
            if (tasks_running || tasks.empty()) return;
            tasks_running = true;
        }
        bool leaves = false;
        for (;;) {
            std::optional<State::LeaseCallback> told;  // first, so that what the callback captured goes before it
            std::optional<Task> next;
            LeaseReplacedCallback hook;
            {
                std::lock_guard<std::mutex> lock(mu);
                leaves = !tasks.empty() && !closed && !may_try && tasks.front().again;
                if (tasks.empty() || closed || leaves) {
                    tasks_running = false;
                    break;
                }
                // Under `mu`: a close of the set that finds nothing told has closed the lease before.
                if (auto s = set.lock()) told.emplace(std::move(s));
                next.emplace(std::move(tasks.front()));
                tasks.pop_front();
                if (next->replaced.has_value() && next->hook) hook = on_replaced;
            }
            if (next->over.has_value()) {
                tell_end(*next);
                continue;
            }
            if (!may_call()) continue;
            carry_all(next->replaced->new_route);  // before the hook, which then finds them on the new handle
            if (!hook) continue;
            const void* outer = std::exchange(g_in_lease_hook, this);
            call_back("lease_replaced", [&] { hook(*next->replaced); });
            g_in_lease_hook = outer;
        }
        cv.notify_all();  // a release that waits for them
        if (leaves) post_tasks();
        sweep();
    }

    // [ROUTE-LEASE R11] The lease's end: each carried subscription's, then its own. A close in one of them stops it.
    void tell_end(Task& task) noexcept {
        for (const auto& c : task.ended) {
            {
                std::lock_guard<std::mutex> lock(mu);
                if (closed) break;
            }
            finish_carried(c, *task.over);
        }
        LeaseReplacedCallback hook;
        EndCallback cb;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (closed) {
                // The others end without their callbacks.
            } else {
                hook = std::move(on_replaced);
                on_replaced = {};
                cb = std::move(on_end);
                on_end = {};
            }
        }
        // It waits for an end handler that the subscription's own end has begun: the lease's comes last (R12).
        for (const auto& c : task.ended) carried_end(*c);
        if (cb) call_back("lease_end", [&] { cb(*task.over); });
    }

    // Ends one of them for the consumer, unless it has ended already: no handler of it starts any more, then its end
    // callback runs, as the Runtime's own end would run it.
    void finish_carried(const std::shared_ptr<CarriedSub>& c, ErrorCode code) noexcept {
        Subscription part;
        EndCallback cb;
        {
            std::lock_guard<std::mutex> lock(c->mu);
            if (c->over) return;
            c->over = true;
            part = std::move(c->current);
            cb = std::move(c->on_end);
            c->on_end = {};
        }
        const std::shared_ptr<SubShared> sub = part.held();
        part = Subscription{};
        if (!cb) return;
        const ActiveRouteHandlerGuard rg(sub ? sub->route_id : 0);
        const ActiveSubHandlerGuard sg(sub.get());
        call_back("subscription_end", [&] { cb(code); });
    }

    // [ROUTE-LEASE R6] The end callback of a carried subscription's part on the handle `rid`. A handle's end is never a
    // subscription's [SPEC INTERFACE l.1477], so each end that comes here is the subscription's own: the Runtime's
    // [SPEC RUNTIME l.961], or the SDK's (past the delivery bound, an event that does not decode).
    static EndCallback part_end(const std::shared_ptr<CarriedSub>& c, std::uint64_t rid) {
        return EndCallback([weak = std::weak_ptr<CarriedSub>(c), rid](ErrorCode reason) {
            const auto held = weak.lock();
            if (!held) return;
            EndCallback cb;
            {
                std::lock_guard<std::mutex> lock(held->mu);
                if (held->over || held->on != rid) return;
                held->over = true;
                cb = std::move(held->on_end);
                held->on_end = {};
            }
            if (cb) cb(reason);
        });
    }

    // A refusal of a resubscription that a later handle may not repeat.
    static bool carry_again(ErrorCode code) noexcept {
        return code == ErrorCode::NotAuthorised || code == ErrorCode::NotReady || code == ErrorCode::Transport;
    }

    // [ROUTE-LEASE R6; G1412, G1417] Moves `c` to the handle `to`: subscribes there, ends the part on the old handle at
    // the binding, and lets the new part deliver first what the old one had left. It waits for no handler. A refusal
    // that `carry_again` allows leaves the old part, which goes on as long as its handle, and `carry_all` tries again:
    // then this is true. Any other ends the subscription, with that code, once its events are delivered. So does one of
    // those when the old part can deliver no more, and enough of them came in a row for long enough.
    bool carry_one(const std::shared_ptr<CarriedSub>& c, const Route& to) noexcept {
        bool refused = false;
        catch_all([&] {
            std::shared_ptr<SubShared> old;
            {
                std::lock_guard<std::mutex> lock(c->mu);
                if (c->over || c->on == to.route_id()) return;
                old = c->current.held();
            }
            if (!old) return;
            auto next = c->make(to, part_end(c, to.route_id()), /*held=*/true);
            if (!next) {
                const ErrorCode code = next.error().code;
                if (carry_again(code)) {
                    // [ROUTE-LEASE R7] This SDK's own, for the thread that it was made on, says nothing of the route.
                    if (next.error().own_refusal != OwnRefusal::None) return;
                    const std::uint64_t t = now().mono;
                    std::lock_guard<std::mutex> lock(c->mu);
                    if (c->refused++ == 0) c->refused_at = t;
                    refused = c->refused < kLeaseCarryRefusals || t < ms_after(c->refused_at, kLeaseCarryEndMs) ||
                              !old->cut_off();
                    if (refused) return;
                }
                (void)old->unsubscribe();
                if (!old->signal_runtime_end(code)) finish_carried(c, code);
                return;
            }
            (void)old->unsubscribe();
            pause_for_test("subscribed again");
            const std::shared_ptr<SubShared> heir = next->held();
            // From before the hand-over, so that an end which `next` tells at once finds it to be the subscription's.
            // Nothing of the module runs meanwhile, and nothing is waited for.
            std::lock_guard<std::mutex> lock(c->mu);
            if (c->over) return;                // ended meanwhile, and so is `next`
            if (!old->hand_over(heir)) return;  // its own end is on its way: `next` goes
            pause_for_test("handed over");
            (void)c->current.take();            // over: its route's release has the rest
            c->current = std::move(*next);
            c->on = to.route_id();
            c->refused = 0;
        });
        return refused;
    }
    // [ROUTE-LEASE R6; G1417] One try for all that are not on `to`. What is left then has the lease's pause.
    void carry_all(const Route& to) noexcept {
        std::vector<std::shared_ptr<CarriedSub>> list;
        catch_all([&] {
            std::lock_guard<std::mutex> lock(mu);
            for (const auto& w : carried) {
                if (auto c = w.lock()) list.push_back(std::move(c));
            }
        });
        bool refused = false;
        for (const auto& c : list) refused = carry_one(c, to) || refused;
        const bool behind = std::any_of(list.begin(), list.end(), [&](const std::shared_ptr<CarriedSub>& c) {
            std::lock_guard<std::mutex> lock(c->mu);
            return c->leaving || (!c->over && c->on != to.route_id());
        });
        const std::uint64_t t = behind ? now().mono : 0;
        std::lock_guard<std::mutex> lock(mu);
        carry_at = behind ? std::optional<std::uint64_t>(ms_after(t, carry_pause)) : std::nullopt;
        if (!behind) {
            carry_pause = kLeaseCarryPauseMs;
        } else if (refused) {
            carry_pause = std::min(2 * carry_pause, kLeaseCarryPauseMaxMs);
        }
    }

    // [ROUTE-LEASE R6; G1417] A use tries again what is not on the current handle, once its pause is over: a renewal
    // that keeps the handle makes no replacement, so that alone would leave it silent. Not in a lease that is over, or
    // whose binding's release has begun and will come to it: it holds its handle still while that waits for a renewal,
    // and refuses the use (R11).
    void carry_if_due(const LeaseTime& t) {
        std::lock_guard<std::mutex> lock(mu);
        if (!carry_at.has_value() || t.mono < *carry_at) return;
        const std::shared_ptr<State> s = closed ? nullptr : live_set();
        if (over.has_value() || !s || release_has_begun(*s) || !has_handle_locked(0)) return;
        Task task;
        task.replaced.emplace(LeaseReplacement{current, current, false});
        task.hook = false;
        task.again = true;
        tasks.push_back(std::move(task));
        carry_at.reset();
    }

    // [ROUTE-LEASE R6] A subscription the lease carries: its first part on the handle a use gets now. `keep` is the
    // consumer's hold of the lease, which the subscription shares.
    Result<Subscription> subscribe_carried(
        std::function<Result<Subscription>(const Route&, EndCallback, bool)> make, EndCallback on_sub_end,
        std::shared_ptr<void> keep) {
        auto r = acquire(Need{});
        if (!r) return unexpected(std::move(r).error());
        auto c = std::make_shared<CarriedSub>();
        c->make = std::move(make);
        c->on_end = std::move(on_sub_end);
        c->on = r->route_id();  // before the part, whose end may come at once
        auto first = c->make(*r, part_end(c, r->route_id()), /*held=*/false);
        if (!first) return unexpected(std::move(first).error());
        {
            std::lock_guard<std::mutex> lock(c->mu);
            c->current = std::move(*first);
        }
        bool moved = false;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (over.has_value()) return unexpected(over_failure(*over));
            if (closed_locked()) return unexpected(closed_failure());
            std::erase_if(carried, [](const std::weak_ptr<CarriedSub>& w) { return w.expired(); });
            carried.push_back(c);
            moved = current && current.route_id() != r->route_id();
            if (moved) {  // a replacement since the use: carried now, as at the replacement
                Task task;
                task.replaced.emplace(LeaseReplacement{*r, current, false});
                task.hook = false;
                tasks.push_back(std::move(task));
            }
        }
        if (moved) dispatch(/*here=*/true);
        return Subscription::carried_by_lease(std::move(c), std::move(keep));
    }

    // --- The close (R4, R8, R11, R12) -----------------------------------------------------------------

    // [ROUTE-LEASE R11] Closes a route by its name: until then it keeps an admission alive [SPEC RUNTIME l.2997]. On a
    // thread that may not block it is a prepared call that nobody waits for.
    void close_by_name(const std::shared_ptr<State>& s, const std::string& rid, bool may_block) noexcept {
        if (!s || rid.empty()) return;
        catch_all([&] {
            const auto params = encode_close_route_request(rid, std::nullopt);
            if (may_block && !is_non_blocking_thread()) {
                (void)RouteSet::call_rc_raw_in(s, "close_route", params, false, /*during_closing=*/true);
                return;
            }
            // Counted until its answer came, or the call went without one.
            struct Ticket {
                std::shared_ptr<LeaseShared> lease;
                ~Ticket() {
                    if (lease) lease->close_answered();
                }
            };
            auto ticket = std::make_shared<Ticket>();
            {
                std::lock_guard<std::mutex> lock(mu);
                ++closing_calls;
            }
            ticket->lease = shared_from_this();
            (void)BackgroundCall::start(
                s, "close_route", params, [ticket](const Result<std::vector<std::uint8_t>>&) {},
                CallOutlives::BindingRelease);
        });
    }
    // Closes by their names the routes that wait for it, which a thread that is to do so may not have come to: a remote
    // binding's release does it for that one, and waits for those that are at it.
    void close_routes(const std::shared_ptr<State>& s, bool may_block) noexcept {
        if (!s) return;
        std::vector<std::string> routes;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (to_close.empty()) return;
            routes.swap(to_close);
            ++closing_calls;
        }
        for (const std::string& rid : routes) close_by_name(s, rid, may_block);
        close_answered();
    }
    void close_answered() noexcept {
        std::vector<DoneCallback> done;
        {
            std::lock_guard<std::mutex> lock(mu);
            --closing_calls;
            catch_all([&] { done = take_closers_locked(); });
        }
        cv.notify_all();
        tell_closed(std::move(done));
    }

    bool all_done_locked() const noexcept { return closed && !renewing && to_close.empty() && closing_calls == 0; }
    std::vector<DoneCallback> take_closers_locked() {
        return all_done_locked() ? std::exchange(closers, {}) : std::vector<DoneCallback>{};
    }
    void tell_closed(std::vector<DoneCallback> done) noexcept {
        for (auto& cb : done) {
            catch_all([&] {
                (void)post([self = shared_from_this(), cb = std::move(cb)] {
                    self->call_back("lease_closed", [&] { cb(); });
                });
            });
        }
    }

    // `by_set`: the route set that closes. An open that has been asked for goes on in either case, and its route is
    // closed when the answer names it.
    void close(const std::shared_ptr<State>& by_set) noexcept {
        const std::shared_ptr<State> s = by_set ? by_set : set.lock();
        // What the lease lets go of, outside `mu` and on this thread: the module's callbacks with what they captured.
        std::vector<Route> drop;
        LeaseReplacedCallback dropped_hook;
        EndCallback dropped_end;
        std::vector<Waiter> dropped_waiters;
        std::deque<Task> dropped_tasks;
        std::vector<std::weak_ptr<CarriedSub>> carried_subs;
        std::shared_ptr<Job> job;
        std::shared_ptr<BackgroundCall> call;
        {
            std::lock_guard<std::mutex> lock(mu);
            job = running.lock();
            if (job && !job->reopen) call = job->call;
            if (!closed) {
                closed = true;
                dropped_hook = std::move(on_replaced);
                on_replaced = {};
                dropped_end = std::move(on_end);
                on_end = {};
                dropped_waiters.swap(waiters);
                dropped_tasks.swap(tasks);
                carried_subs.swap(carried);
                catch_all([&] {
                    if (current) drop.push_back(current);
                    for (Route& r : retired) drop.push_back(std::move(r));
                });
                current = Route{};
                retired.clear();
                if (opened && s && !std::exchange(route_closed, true)) catch_all([&] { to_close.push_back(route_id); });
            }
        }
        cv.notify_all();
        if (call) call->release();
        call.reset();
        job.reset();
        // [ROUTE-LEASE R6] Its carried subscriptions end, without their `on_end`; an end that was still to be told too.
        for (const auto& w : carried_subs) {
            if (const auto c = w.lock()) carried_end(*c);
        }
        for (const Task& task : dropped_tasks) {
            for (const auto& c : task.ended) carried_end(*c);
        }
        release_routes(drop);
        pause_for_test("closing");
        close_routes(s, /*may_block=*/true);
        end_clocks();
    }

    // [ROUTE-LEASE R8] Closes, and tells when nothing of the lease runs any more.
    void close_async(DoneCallback cb) noexcept {
        close(nullptr);
        if (!cb) return;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (!all_done_locked()) {
                catch_all([&] { closers.push_back(cb); });
                return;
            }
        }
        call_back("lease_closed", [&] { cb(); });
    }

    // [ROUTE-LEASE R11; G1409] Its remote binding is released, on a thread that may wait. In order: no use begins and
    // none is left, the route is closed by its name, the handles are released, the consumer is told, unless it is
    // silenced, and the lease is closed.
    void end_with_binding(const std::shared_ptr<State>& s) noexcept {
        std::vector<Route> drop;
        std::shared_ptr<Job> job;
        std::shared_ptr<BackgroundCall> call;
        bool tells = false;
        bool was_closed = false;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (!closed && !over.has_value()) {
                over = ErrorCode::NotReady;
                tells = true;
            }
            job = running.lock();
            if (job && !job->reopen) call = job->call;
        }
        cv.notify_all();
        if (call) call->release();
        call.reset();
        job.reset();
        {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait(lock, [this] { return !renewing; });
            was_closed = closed;
            if (!closed) {
                catch_all([&] {
                    if (current) drop.push_back(std::exchange(current, Route{}));
                    for (Route& r : retired) drop.push_back(std::move(r));
                });
                retired.clear();
                if (opened && !std::exchange(route_closed, true)) catch_all([&] { to_close.push_back(route_id); });
            }
        }
        close_routes(s, /*may_block=*/true);  // also what a close on another thread has not come to
        {
            // Another thread's, or this one's in the background: destroy's sweep on a thread that may not block.
            std::unique_lock<std::mutex> lock(mu);
            cv.wait(lock, [this] { return closing_calls == 0; });
        }
        if (was_closed) return;
        release_routes(drop);
        if (tells) {
            std::lock_guard<std::mutex> lock(mu);
            if (!closed) catch_all([&] { tell_end_locked(ErrorCode::NotReady); });
        }
        // Until all is told: a use that ran them meanwhile may have left a try, and this end behind it (`run_tasks`).
        for (bool again = true; again;) {
            bool ran = true;  // else the module's thread takes nothing any more
            if (core != nullptr && core->confined && core->module_thread) {
                ran = core->module_thread->call_sync([this] { run_tasks(/*may_try=*/true); });
            } else {
                run_tasks(/*may_try=*/true);
            }
            std::unique_lock<std::mutex> lock(mu);
            cv.wait(lock, [this] { return !tasks_running; });
            again = ran && !tasks.empty() && !closed;
        }
        close(s);
    }

    std::string runtime_route_id() {
        std::lock_guard<std::mutex> lock(mu);
        return route_id;
    }
    std::optional<std::uint64_t> current_expires_at() {
        std::lock_guard<std::mutex> lock(mu);
        return term.end.has_value() ? std::optional<std::uint64_t>(term.end->wall) : std::nullopt;
    }
};

template <class F>
Result<std::shared_ptr<BackgroundCall>> BackgroundCall::start(const std::shared_ptr<RouteSet::State>& set,
                                                              std::string_view method,
                                                              const std::vector<std::uint8_t>& params, F on_answer,
                                                              CallOutlives outlives) {
    auto self = std::make_shared<BackgroundCall>();
    CompletionCallback cb([self, fn = std::move(on_answer)](Result<std::vector<std::uint8_t>> raw) mutable {
        self->release();  // inside its own completion: handed off (IF l.2043)
        fn(std::move(raw));
    });
    auto prep = RouteSet::prepare_rc_worker_in(set, method, params, std::nullopt, std::move(cb), CompletionCallback{},
                                               /*sensitive_resp=*/false, nullptr, nullptr, nullptr, outlives);
    if (!prep) return unexpected(std::move(prep).error());
    PreparedCall call = std::move(*prep);
    if (auto st = call.submit(); !st) return unexpected(std::move(st).error());
    std::lock_guard<std::mutex> lock(self->mu);
    if (!self->over) self->call.emplace(std::move(call));
    return self;
}

inline void close_lease(LeaseShared& lease, const std::shared_ptr<void>& by_set) noexcept {
    lease.close(std::static_pointer_cast<LeaseShared::State>(by_set));
}

// The consumer's hold of a lease: its copies share it, and so does each subscription that the lease carries. With the
// last one the lease closes. The lease's own parts (a helper thread, a call's completion, a posted task) hold the lease
// only.
struct LeaseHold {
    std::shared_ptr<LeaseShared> lease;
    explicit LeaseHold(std::shared_ptr<LeaseShared> l) noexcept : lease(std::move(l)) {}
    LeaseHold(const LeaseHold&) = delete;
    LeaseHold& operator=(const LeaseHold&) = delete;
    ~LeaseHold() { lease->close(nullptr); }
};

}  // namespace detail

inline void RouteSet::end_leases() noexcept {
    const std::shared_ptr<State> state = state_;
    if (!state) return;
    for (const auto& weak : state->known_leases()) {
        if (const auto lease = weak.lock()) lease->end_with_binding(state);
    }
    // Also a callback of a lease that was closed before. This is a release, so `close` after it waits for none.
    state->wait_lease_callbacks();
}

// [ROUTE-LEASE] One route kept usable for as long as a consumer needs it: renewed ahead of its expiry, or after its
// handle's end (R2), re-opened after the route's end (R4). A renewal keeps the handle and its subscriptions wherever the
// Runtime applied it to them. Where a new handle is needed, the old one is kept until its own end (R5), the lease
// carries its subscriptions over, and a hook tells (R6). Made by `RouteSet::lease`.
//
// Copies share one lease, and so does each subscription made through it. It is closed by `close`, with its route set, or
// with the last copy.
//
// Off a confined module's thread a use may block on the renewal or the open. On it (R8) they run in the background:
// `route` hands out the current handle while it has the deadline left, and refuses with `NOT_READY` (retry-safe, nothing
// dispatched) meanwhile; `route_async` calls back once a handle has it.
//
// The lease's callbacks (R12) run after its own work and never under its lock: on the module thread of a confined
// instance; else on the thread of the use that found them due, or on the service thread when that use is made inside a
// route's handler or a completion. Each may close the lease, and the hook and the lease's end its route set. Off the
// module thread, one that another thread has begun may still run when the lease's `close` returns, but not when its
// route set's does.
class RouteLease {
public:
    RouteLease() noexcept = default;
    explicit operator bool() const noexcept { return hold_ != nullptr; }

    // The handle for a call that needs `deadline_ms` (none: any time left). It renews first when due (R2) or when the
    // handle's end was reported, and opens a new route when a refused renewal finds the handle gone (R4). A failed
    // renewal keeps the current handle while it has the deadline left.
    Result<Route> route(std::optional<std::uint64_t> deadline_ms = std::nullopt) const {
        if (!hold_) return unexpected(empty_failure());
        return hold_->lease->acquire({deadline_ms, 0, false});
    }

    // [ROUTE-LEASE R7] A handle other than `refused`, which refused a call with a code that `retry_is_safe` allows:
    // after a renewal, or an open when the route ended. The failure when there is none. Inside a handler of `refused`'s
    // route it opens none, for the refusal may be this SDK's own: only a renewal gives another handle there. Not for a
    // call that was refused because its thread may not block: `retry_is_safe(failure)` is false for it.
    Result<Route> route_instead_of(const Route& refused, std::optional<std::uint64_t> deadline_ms = std::nullopt) const {
        if (!hold_) return unexpected(empty_failure());
        return hold_->lease->acquire(
            {deadline_ms, refused.route_id(), false, detail::is_in_route_handler(refused.route_id())});
    }

    // [ROUTE-LEASE R8] Calls `on_route` with a handle that has `deadline_ms` left, or with the renewal's or the open's
    // failure: at once when the current handle has it, or when no renewal can give it; else when the renewal or the open
    // ends. On a confined module's thread it never blocks and calls back there; elsewhere it is `route`, called back
    // before it returns. A lease that is closed meanwhile calls back no more.
    void route_async(std::optional<std::uint64_t> deadline_ms, LeaseRouteCallback on_route) const {
        if (!hold_) {
            if (on_route) on_route(unexpected(empty_failure()));
            return;
        }
        hold_->lease->route_async(deadline_ms, std::move(on_route));
    }

    // [ROUTE-LEASE R6] For a consumer that only listens, and so never uses the lease for a call: renews when due and
    // re-opens when the route ended. Call it from a loop or a timer, at most half of max(validity / 10, 5 s) apart; once
    // a second is a good default. Off a confined module's thread it answers a failed renewal, the current handle
    // staying: act on it, since nothing else tells a listener that the lease has nothing for it. On that thread the
    // renewal runs in the background, and only a lease that is over or closed is refused.
    Result<void> renew_if_due() const {
        if (!hold_) return unexpected(empty_failure());
        return hold_->lease->renew_if_due();
    }

    // [ROUTE-LEASE R2; G1411] One renewal although none is due, also in the pause after one that gained nothing. For a
    // listener whose provider ends an admission that had no traffic for a while (R11). It answers success when the
    // Runtime renewed the route and the lease has a handle, also when nothing was gained. While a renewal runs it takes
    // that one's answer. On a confined module's thread it only begins it: `renew_now_async` calls back with the answer,
    // and elsewhere before it returns.
    Result<void> renew_now() const {
        if (!hold_) return unexpected(empty_failure());
        return hold_->lease->renew_now();
    }
    void renew_now_async(LeaseDoneCallback on_done) const {
        if (!hold_) {
            if (on_done) on_done(unexpected(empty_failure()));
            return;
        }
        hold_->lease->renew_now_async(std::move(on_done));
    }

    // [IMPL] The failure of the last renewal or open, one on demand included, until one succeeds; none before the first.
    // Of a lease that has ended or is closed: what each use of it answers. In the pause after a failed renewal
    // `renew_if_due` answers success, since the handle still fits, and another thread's use may have run the renewal:
    // whoever tells of the lease's state asks this as well. It asks the Runtime nothing.
    std::optional<Failure> renewal_failure() const {
        return hold_ ? hold_->lease->renewal_failure() : std::optional<Failure>();
    }

    // [ROUTE-LEASE R2; G1411] How many milliseconds the current handle still lives, as far as the lease knows: the
    // largest value when it has no known end, none when there is no live handle. It asks the Runtime nothing.
    std::optional<std::uint64_t> left_ms() const {
        return hold_ ? hold_->lease->left_ms() : std::optional<std::uint64_t>();
    }

    // [ROUTE-LEASE R6] A typed subscription that the lease carries. It is made on the current handle, and stays there
    // across each renewal that keeps the handle. At a replacement, before the hook runs, it goes on on the new handle:
    // subscribed there first, then ended on the old one, whose events that were waiting for the handler come first. The
    // consumer holds one `Subscription` throughout; `unsubscribe` or its end stops it.
    // - `on_end` hears the subscription's own end, once: the Runtime's (`NOT_AUTHORISED` when the consumer may no longer
    //   receive the event), the SDK's (`MODULE_ERROR`, as `Route::subscribe`'s), a resubscription refused with a
    //   contract error (that code), or the lease's end (R11). A handle's end is none, and is carried past. A closed
    //   lease ends it without `on_end`.
    // - A resubscription refused with NOT_AUTHORISED, NOT_READY or TRANSPORT_ERROR is tried again [G1417]: at the next
    //   replacement, and at a use of the lease after a pause of 1 s, doubled each time up to 30 s. The old part goes on
    //   until its handle ends. After that a refusal ends the subscription when it is at least the fifth in a row and
    //   comes 15 s or more after the first: `on_end` hears its code, with a use each second after about 15 s.
    // - An event may come twice at a replacement. Nothing is replayed, and a gap is possible when the old session ended
    //   before the new part was made (R6): read the state again where that matters. A consumer that only listens calls
    //   `renew_if_due`.
    template <class Ev, class OnEvent>
    Result<Subscription> subscribe(std::string_view event_name, OnEvent&& on_event, EndCallback on_end = {},
                                   bool sensitive = false,
                                   std::size_t delivery_bound = kMaxSubscriptionDeliveries) const {
        if (!hold_) return unexpected(empty_failure());
        auto fn = std::make_shared<std::decay_t<OnEvent>>(std::forward<OnEvent>(on_event));
        std::string name(event_name);
        return hold_->lease->subscribe_carried(
            [fn, name, sensitive, delivery_bound](const Route& r, EndCallback end, bool held) {
                return r.subscribe_part(name, delivery_bound,
                                        Route::typed_handler<Ev>(name, [fn](Ev& ev) { (*fn)(ev); }, sensitive),
                                        std::move(end), held);
            },
            std::move(on_end), hold_);
    }

    // [ROUTE-LEASE R7] `f(route)` on the lease's handle, and once more on another one when it failed with a code that
    // `retry_is_safe` allows. `f` returns a `Result`. Build the request outside it, so a retry reuses its idempotency
    // values. The lease's own refusal is not retried: no handle refused anything. Nor is a blocking call that this SDK
    // refused because the thread may not block. One refused inside a handler of the lease's own route runs once more on
    // another handle for the same route: each such call costs a renewal, a handle and a move of the subscriptions, so
    // use the asynchronous forms outside the handler. When that renewal is refused, the first failure stands.
    template <class F>
    std::invoke_result_t<F&, const Route&> call(F&& f, std::optional<std::uint64_t> deadline_ms = std::nullopt) const {
        using R = std::invoke_result_t<F&, const Route&>;
        auto first_route = route(deadline_ms);
        if (!first_route) return R(unexpected(std::move(first_route).error()));
        R first = f(*first_route);
        if (first.has_value() || !retry_is_safe(first.error())) return first;
        const bool in_handler = first.error().own_refusal == OwnRefusal::Handler;
        auto again = hold_->lease->acquire({deadline_ms, first_route->route_id(), false, in_handler});
        if (!again || again->route_id() == first_route->route_id()) return first;
        return f(*again);
    }

    // The Runtime's identifier of the current route (`RouteRecordSummary::route_id`), empty before the first open.
    std::string runtime_route_id() const { return hold_ ? hold_->lease->runtime_route_id() : std::string(); }
    // The end that the lease counts to, Unix milliseconds: the route's `expires_at`, or the earlier end of a remote
    // session (R2). None when it knows none, or before the first open.
    std::optional<std::uint64_t> expires_at() const {
        return hold_ ? hold_->lease->current_expires_at() : std::optional<std::uint64_t>();
    }

    // Releases the lease's handles and closes its route at the Runtime. The lease opens nothing more, and calls no
    // callback and no clock any more; what they captured goes on this thread. It returns at once on a confined module's
    // thread, where `close_route` and a handle that is being made end in the background: `close_async` calls back when
    // they have. But it waits for a reading of a given clock, on any thread: so never close from inside one (R8).
    void close() const noexcept {
        if (hold_) hold_->lease->close(nullptr);
    }
    void close_async(DoneCallback on_closed) const noexcept {
        if (hold_) {
            hold_->lease->close_async(std::move(on_closed));
        } else if (on_closed) {
            catch_all([&] { on_closed(); });
        }
    }

private:
    friend class RouteSet;
    explicit RouteLease(std::shared_ptr<detail::LeaseHold> hold) noexcept : hold_(std::move(hold)) {}
    static Failure empty_failure() { return Failure(ErrorCode::NotReady, "the lease is empty"); }

    std::shared_ptr<detail::LeaseHold> hold_;
};

inline Result<RouteLease> RouteSet::lease(const RouteRequest& request, LeaseOptions options) const {
    const std::shared_ptr<State> state = state_;
    if (!state || state->rc == nullptr) {
        return unexpected(Failure(ErrorCode::NotReady, "Runtime Control binding is unavailable"));
    }
    if (request.cardinality != RouteCardinality::Single) {
        return unexpected(Failure(ErrorCode::InvalidParams, "a lease is one route: cardinality single"));
    }
    if (request.schema_cbor.empty()) return unexpected(Failure(ErrorCode::InvalidParams, "an empty schema"));
    auto shared = std::make_shared<detail::LeaseShared>();
    shared->set = state;
    shared->set_closes = state->closes.load(std::memory_order_acquire);
    shared->remote_rc_id = state->remote_rc_id;
    shared->core = state->core;
    shared->silence = state->silence;
    shared->request = request;
    shared->clock = std::move(options.clock);
    shared->monotonic = std::move(options.monotonic);
    shared->on_replaced = std::move(options.on_replaced);
    shared->on_end = std::move(options.on_end);
    if (state->is_remote) {
        const auto remote = state->remote_rc.lock();
        if (!remote || !remote->is_live()) {
            return unexpected(Failure(ErrorCode::NotReady, "the remote Runtime Control binding is released"));
        }
        shared->open_admission = remote->open_admission;
    }
    {
        std::lock_guard<std::mutex> lock(state->mu);
        std::erase_if(state->leases, [](const std::weak_ptr<detail::LeaseShared>& w) { return w.expired(); });
        state->leases.push_back(shared);
    }
    return RouteLease(std::make_shared<detail::LeaseHold>(std::move(shared)));
}

// [ROUTE-LEASE R9] What a generated typed client calls through: one handle, or a lease's at each call, retried as
// `RouteLease::call` does (a prepared or coroutine call when its preparation was refused). A client made from one
// handle keeps it until it fails; one made from a lease follows the renewals. A subscription made through a client on a
// lease is the lease's to carry to each new handle (`RouteLease::subscribe`, R6).
class ClientRoute {
public:
    ClientRoute() noexcept = default;
    explicit ClientRoute(Route route) noexcept : route_(std::move(route)) {}
    explicit ClientRoute(RouteLease lease) noexcept : lease_(std::move(lease)) {}

    explicit operator bool() const noexcept { return static_cast<bool>(lease_) || static_cast<bool>(route_); }
    // The one handle; empty for a client on a lease.
    const Route& route() const noexcept { return route_; }
    Route& route() noexcept { return route_; }
    const RouteLease& lease() const noexcept { return lease_; }

    template <class Req, class Resp>
    Result<Resp> call_typed(std::string_view method, const Req& req, bool sensitive_req = false,
                            bool sensitive_resp = false) const {
        if (!lease_) return route_.call_typed<Req, Resp>(method, req, sensitive_req, sensitive_resp);
        // [ROUTE-LEASE R7] Before the lease looks at its end: nothing starts, a renewal that is due included.
        if (is_non_blocking_thread()) return unexpected(Route::refused_on_this_thread());
        return lease_.call(
            [&](const Route& r) { return r.call_typed<Req, Resp>(method, req, sensitive_req, sensitive_resp); });
    }

    template <class Req, class Resp>
    AsyncCall<Resp> call_async_typed(std::string_view method, const Req& req,
                                     std::optional<std::uint64_t> timeout_ms = std::nullopt, bool sensitive_req = false,
                                     bool sensitive_resp = false) const {
        if (!lease_) return route_.call_async_typed<Req, Resp>(method, req, timeout_ms, sensitive_req, sensitive_resp);
        auto r = lease_.route(timeout_ms);
        if (!r) return AsyncCall<Resp>(unexpected(std::move(r).error()));
        AsyncCall<Resp> first = r->call_async_typed<Req, Resp>(method, req, timeout_ms, sensitive_req, sensitive_resp);
        const std::optional<ErrorCode> refused = first.immediate_failure();
        if (!refused.has_value() || !retry_is_safe(*refused)) return first;
        auto again = lease_.route_instead_of(*r, timeout_ms);
        if (!again || again->route_id() == r->route_id()) return first;
        return again->call_async_typed<Req, Resp>(method, req, timeout_ms, sensitive_req, sensitive_resp);
    }

    template <class Req, class Resp, class OnDone>
    Result<PreparedCall> prepare_typed(std::string_view method, const Req& req, std::optional<std::uint64_t> timeout_ms,
                                       OnDone&& on_done, bool sensitive_req = false,
                                       bool sensitive_resp = false) const {
        if (!lease_) {
            return route_.prepare_typed<Req, Resp>(method, req, timeout_ms, std::forward<OnDone>(on_done),
                                                   sensitive_req, sensitive_resp);
        }
        // The preparation that succeeds gets the callback.
        auto fn = std::make_shared<std::decay_t<OnDone>>(std::forward<OnDone>(on_done));
        return lease_.call(
            [&](const Route& r) {
                return r.prepare_typed<Req, Resp>(
                    method, req, timeout_ms, [fn](Result<Resp> out) { (*fn)(std::move(out)); }, sensitive_req,
                    sensitive_resp);
            },
            timeout_ms);
    }

    template <class Ev, class OnEvent>
    Result<Subscription> subscribe(std::string_view event_name, OnEvent&& on_event, EndCallback on_end = {},
                                   bool sensitive = false,
                                   std::size_t delivery_bound = kMaxSubscriptionDeliveries) const {
        if (!lease_) {
            return route_.subscribe<Ev>(event_name, std::forward<OnEvent>(on_event), std::move(on_end), sensitive,
                                        delivery_bound);
        }
        return lease_.subscribe<Ev>(event_name, std::forward<OnEvent>(on_event), std::move(on_end), sensitive,
                                    delivery_bound);
    }

private:
    Route route_;
    RouteLease lease_;
};

LOGOS_SDK_END

#endif  // LOGOS_SDK_CONSUMER_HPP
