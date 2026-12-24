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
#include "executor.hpp"
#include "expected.hpp"
#include "failure.hpp"
#include "guard.hpp"
#include "owner.hpp"
#include "payload.hpp"
#include "resume.hpp"
#include "runtime.hpp"
#include "schema.hpp"
#include "task.hpp"
#include "utf8.hpp"
#include "wipe.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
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

inline Result<void> check_runtime_control(
    const logos_runtime_control_binding_t* b,
    std::optional<std::array<std::uint8_t, 32>> expected_schema_root = std::nullopt) {
    constexpr std::string_view what = "Runtime Control binding";
    if (b == nullptr || b->vtable == nullptr) return unexpected(module_error("Runtime Control binding: null vtable"));
    if (b->state == nullptr) return unexpected(module_error("Runtime Control binding: null state"));
    const logos_runtime_control_vtable_t* v = b->vtable;
    constexpr std::size_t kExtent =
        offsetof(logos_runtime_control_vtable_t, observe_subscription_end) + sizeof(v->observe_subscription_end);
    if (auto r = versioned(what, v->abi_version, v->struct_size, kRuntimeControlVtableAbiVersion, kExtent); !r)
        return r;
    if (expected_schema_root.has_value() && std::memcmp(v->schema_root, expected_schema_root->data(), 32) != 0) {
        return unexpected(Failure(ErrorCode::VersionMismatch, "Runtime Control binding: schema_root mismatch"));
    }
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

inline Result<void> check_init_input(
    const logos_module_init_input_t* input, bool declares_events,
    std::optional<std::array<std::uint8_t, 32>> expected_rc_schema_root = std::nullopt) {
    constexpr std::string_view what = "initialization input";
    if (input == nullptr) return unexpected(module_error("initialization input: null"));
    constexpr std::size_t kExtent =
        offsetof(logos_module_init_input_t, invocation_access) + sizeof(input->invocation_access);
    if (auto r = versioned(what, input->abi_version, input->struct_size, kModuleInitAbiVersion, kExtent); !r)
        return r;
    if (input->runtime_control == nullptr) return unexpected(module_error("initialization input: null runtime_control"));
    if (auto r = check_runtime_control(input->runtime_control, expected_rc_schema_root); !r) return r;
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

inline Result<void> check_caller_view(const logos_caller_view_t& v, bool allow_admission = true) {
    if (v.kind == LOGOS_CALLER_MODULE) {
        if (!check_utf8_view(v.value.module.runtime_instance_id, true) ||
            !check_utf8_view(v.value.module.module_instance_id, true))
            return unexpected(module_error("caller view: a module caller needs both identifiers"));
        return {};
    }
    if (v.kind == LOGOS_CALLER_SYSTEM_SERVICE) {
        if (!check_utf8_view(v.value.system_service, true))
            return unexpected(module_error("caller view: a system-service caller needs a Runtime identifier"));
        return {};
    }
    if (v.kind == LOGOS_CALLER_ADMISSION) {
        if (!check_utf8_view(v.value.admission.target_runtime, true))
            return unexpected(module_error("caller view: an admission caller needs a target Runtime identifier"));
        if (!allow_admission)
            return unexpected(module_error("caller view: provider does not accept admission caller references"));
        return {};
    }
    return unexpected(module_error("caller view: unknown kind"));
}

// [SPEC INTERFACE §2.6, §2.9.3] Rejects an admission-scoped caller on a provider that has not
// opted into `accepts_admission_reference: true`.
inline Result<void> check_admission_caller_allowed(const logos_invocation_context_t* c,
                                                   bool accepts_admission_reference) {
    if (accepts_admission_reference || c == nullptr) return {};
    if (!check_invocation_context(c)) return {};
    logos_caller_view_t view{};
    const logos_result_t r = c->vtable->caller(c, &view);
    if (r.code == LOGOS_OK && view.kind == LOGOS_CALLER_ADMISSION) {
        return unexpected(module_error("provider does not accept admission caller references"));
    }
    return {};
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

// [SPEC INTERFACE §2.9.2, G338] Checks a provider invocation passed to `_MODULE_async_api->submit`.
// A broken precondition aborts the process (the caller broke the ABI, not the module).
inline void check_provider_invocation(const logos_provider_invocation_t* inv) noexcept {
    LOGOS_SDK_REQUIRE(inv != nullptr, "async_provider: null invocation");
    LOGOS_SDK_REQUIRE(inv->abi_version == kAsyncProviderAbiVersion, "async_provider: unsupported invocation abi_version");
    constexpr std::size_t kExtent =
        offsetof(logos_provider_invocation_t, execution_release) + sizeof(inv->execution_release);
    LOGOS_SDK_REQUIRE(inv->struct_size >= kExtent, "async_provider: invocation struct_size too small");
    LOGOS_SDK_REQUIRE(inv->method != nullptr, "async_provider: null invocation method");
    LOGOS_SDK_REQUIRE(inv->complete != nullptr, "async_provider: null invocation complete callback");
    LOGOS_SDK_REQUIRE(inv->execution_release != nullptr, "async_provider: null invocation execution_release callback");
    LOGOS_SDK_REQUIRE(inv->params_cbor != nullptr || inv->params_cbor_len == 0,
                      "async_provider: null params_cbor with nonzero length");
    LOGOS_SDK_REQUIRE(inv->context != nullptr && check_invocation_context(inv->context).has_value(),
                      "async_provider: invalid invocation context");
}

}  // namespace abi_check

// --- Public provider types (shared + confined + async) -------------------------------------------

enum class CallerKind : std::uint8_t {
    Module,
    SystemService,
    Admission,
};

struct Caller {
    CallerKind kind = CallerKind::Module;
    std::string runtime_instance;
    std::optional<std::string> module_instance;
    std::optional<std::array<std::uint8_t, 32>> admission_id;
};

struct ConfigurationRoots {
    std::array<std::uint8_t, 32> schema_root{};
    std::array<std::uint8_t, 32> subtree_root{};
};

class Services;
class Invocation;

namespace detail {

struct InstanceCore;

// Heap-allocated response + diagnostic owner handed to `logos_provider_invocation_t::complete`.
// Wipes all payload/diagnostic buffers before freeing inside its `noexcept` release callback.
struct AsyncResponsePayload {
    std::vector<std::uint8_t> response;
    std::string message;
    std::vector<std::uint8_t> detail;

    ~AsyncResponsePayload() {
        wipe(response);
        wipe(message);
        wipe(detail);
    }

    static void release(void* state) noexcept {
        catch_all([&] { delete static_cast<AsyncResponsePayload*>(state); });
    }
};

struct InvocationState;

// Tracks all active async provider invocations for `request_cancel` and G338 destroy teardown.
class OutstandingSet {
public:
    void insert(logos_provider_invocation_t* raw, std::shared_ptr<InvocationState> st) {
        std::lock_guard<std::mutex> lock(m_);
        map_.emplace(raw, std::move(st));
        count_.fetch_add(1, std::memory_order_relaxed);
    }

    // [SPEC INTERFACE §2.9.2] Calls `execution_release`. The entry goes first: once released, the
    // Runtime may submit another invocation at the same address. Destroy waits for the call to return.
    void release(logos_provider_invocation_t* raw) noexcept {
        {
            std::lock_guard<std::mutex> lock(m_);
            if (map_.erase(raw) > 0) count_.fetch_sub(1, std::memory_order_relaxed);
            ++releasing_;
        }
        raw->execution_release(raw);
        std::lock_guard<std::mutex> lock(m_);
        --releasing_;
        if (map_.empty() && releasing_ == 0) empty_cv_.notify_all();
    }

    std::shared_ptr<InvocationState> find(logos_provider_invocation_t* raw) const noexcept {
        std::lock_guard<std::mutex> lock(m_);
        auto it = map_.find(raw);
        if (it == map_.end()) return nullptr;
        return it->second;
    }

    std::uint64_t count() const noexcept { return count_.load(std::memory_order_relaxed); }

    std::vector<std::shared_ptr<InvocationState>> snapshot() const noexcept {
        std::vector<std::shared_ptr<InvocationState>> snap;
        std::lock_guard<std::mutex> lock(m_);
        snap.reserve(map_.size());
        for (const auto& kv : map_) snap.push_back(kv.second);
        return snap;
    }

    void cancel_all_for_teardown() noexcept;
    void wait_and_complete_not_ready(std::chrono::milliseconds timeout) noexcept;

private:
    mutable std::mutex m_;
    std::condition_variable empty_cv_;
    std::unordered_map<logos_provider_invocation_t*, std::shared_ptr<InvocationState>> map_;
    std::size_t releasing_ = 0;  // `execution_release` calls in progress
    std::atomic<std::uint64_t> count_{0};
};

// Shared state of one module instance (both shared and confined modes; unified 5-step destroy).
struct InstanceCore : std::enable_shared_from_this<InstanceCore> {
    const logos_runtime_control_binding_t* runtime_control = nullptr;
    logos_publish_fn publish_fn = nullptr;
    void* publish_user_data = nullptr;
    logos_invocation_access_t invocation_access{};
    bool confined = false;
    bool accepts_admission_reference = false;

    FailedState failed;
    std::shared_ptr<ReleaseSet> release_set = std::make_shared<ReleaseSet>();
    LazyServiceThread service_thread;
    TaskTracker task_tracker;
    OutstandingSet outstanding;

    // The synchronous calls that wait for an async handler (`sync_call_async_handler`).
    std::mutex bridges_mu;
    std::unordered_set<std::shared_ptr<InvocationState>> bridges;

    // Confined-only components (null in shared mode):
    std::shared_ptr<ModuleThreadState> module_thread;
    std::unique_ptr<ConfinedPublisher> publisher;

    // Blocking lanes (shared and confined modes):
    mutable std::mutex lanes_mu;
    std::vector<std::shared_ptr<Lane>> lanes;
    bool lanes_closed = false;

    // The uses of the Runtime's bindings (`BindingUse`):
    mutable std::mutex uses_mu;
    mutable std::condition_variable uses_cv;
    mutable std::size_t binding_uses = 0;
    bool bindings_ended = false;

    // Destroy's step 2 is over: the author's `destroy()` has returned, and no route lease calls the module back any
    // more (ROUTE-LEASE R12). What it captured may be gone.
    std::atomic<bool> module_gone{false};

    // Shared per-binding Runtime Control subscription hub (one `observe_subscription_end`
    // registration per binding, INTERFACE l.1475; created lazily by `consumer.hpp`).
    mutable std::mutex rc_sub_hub_mu;
    std::shared_ptr<RcSubHubBase> rc_sub_hub;

    void close_rc_sub_hub() noexcept {
        std::shared_ptr<RcSubHubBase> hub;
        {
            std::lock_guard<std::mutex> lock(rc_sub_hub_mu);
            hub = std::move(rc_sub_hub);
        }
        if (hub) hub->close();
    }

    // Shared-mode publish refusal counters (confined mode reads from `publisher`):
    std::atomic<std::uint64_t> shared_publish_refusals{0};
    std::atomic<std::uint32_t> shared_last_publish_refusal_code{0};

    InstanceCore(const logos_module_init_input_t& input, bool is_confined, bool accepts_admission = false)
        : runtime_control(input.runtime_control),
          publish_fn(input.publish),
          publish_user_data(input.publish_user_data),
          invocation_access(input.invocation_access),
          confined(is_confined),
          accepts_admission_reference(accepts_admission),
          service_thread(&failed, &InstanceCore::panic_hook, this) {}

    static void panic_hook(void* ctx, std::string_view method) noexcept {
        if (ctx != nullptr) static_cast<InstanceCore*>(ctx)->on_panic_reported(method, false);
    }

    void submit_report_once(bool deferred) noexcept {
        if (!failed.take_report()) return;
        const BindingUse use(this);
        if (!use) return;
        if (deferred) {
            submit_prepared_report_failure_deferred(runtime_control, release_set, &service_thread, failed.reason());
        } else {
            submit_prepared_report_failure(runtime_control, release_set, &service_thread, failed.reason());
        }
    }

    void on_panic_reported(std::string_view method, bool deferred) noexcept {
        const detail::PanicText reason(method);
        failed.mark_failed(reason.view());
        submit_report_once(deferred);
        drain_lanes_failed();
        answer_waiting_calls();
    }

    void mark_failed_and_report(std::string_view method, bool deferred = false) noexcept {
        const detail::PanicText reason(method);
        failed.mark_failed(reason.view());
        detail::note_caught(method);
        submit_report_once(deferred);
        drain_lanes_failed();
        answer_waiting_calls();
    }

    // [G611, G612] A failed confined instance resumes nothing on its module thread, so the calls that
    // wait for a resume are answered here. The service thread of a shared instance still runs them.
    void answer_waiting_calls() noexcept;

    bool start_confined() noexcept {
        if (!confined) return true;
        if (!catch_all([&] {
                module_thread = std::make_shared<ModuleThreadState>(&failed, &InstanceCore::panic_hook, this);
                publisher = std::make_unique<ConfinedPublisher>();
            })) {
            return false;
        }
        if (!module_thread->start()) return false;
        if (!publisher->start(publish_fn, publish_user_data)) {
            module_thread->close();
            return false;
        }
        return true;
    }

    // Executor for posted coroutine resumes: module thread in confined mode, lazy service thread in shared mode.
    Executor* resume_executor_ensure_started() noexcept {
        if (confined && module_thread) return module_thread.get();
        if (service_thread.ensure_started()) return &service_thread;
        return nullptr;
    }

    bool on_resume_executor() const noexcept {
        if (confined && module_thread) return module_thread->runs_on_this_thread();
        return service_thread.runs_on_this_thread();
    }
    template <class Done>
    void serve_resume_executor_until(Done&& done) noexcept {
        if (confined && module_thread) return module_thread->serve_until(done);
        service_thread.serve_until(done);
    }
    void wake_resume_executor() noexcept {
        if (confined && module_thread) return module_thread->wake();
        service_thread.wake();
    }

    std::shared_ptr<Lane> add_lane(LaneConfig cfg) {
        auto lane = std::make_shared<Lane>(std::move(cfg), &failed, &InstanceCore::panic_hook, this, weak_from_this());
        std::lock_guard<std::mutex> lock(lanes_mu);
        if (lanes_closed || !lane->start()) return nullptr;
        lanes.push_back(lane);
        return lane;
    }

    void sweep_lanes_cancelled() noexcept {
        std::vector<std::shared_ptr<Lane>> snap;
        {
            std::lock_guard<std::mutex> lock(lanes_mu);
            snap = lanes;
        }
        for (auto& l : snap) {
            if (l) l->sweep_cancelled();
        }
    }

    void drain_lanes_failed() noexcept {
        std::vector<std::shared_ptr<Lane>> snap;
        {
            std::lock_guard<std::mutex> lock(lanes_mu);
            snap = lanes;
        }
        for (auto& l : snap) {
            if (l) l->drain_failed();
        }
    }

    void close_lanes() noexcept {
        std::vector<std::shared_ptr<Lane>> snap;
        {
            std::lock_guard<std::mutex> lock(lanes_mu);
            lanes_closed = true;
            snap = lanes;
        }
        for (auto& l : snap) {
            if (l) l->close();
        }
    }

    std::uint64_t running_lane_jobs() const noexcept {
        std::uint64_t total = 0;
        std::lock_guard<std::mutex> lock(lanes_mu);
        for (const auto& l : lanes) {
            if (l) total += l->running_jobs();
        }
        return total;
    }

    // [SPEC INTERFACE l.1956-1958; plan §3.3] One use of the Runtime's bindings: Runtime Control, publish
    // and the invocation access. Destroy waits for those in progress, and none begins after it, so a job
    // left running (`DestroyPolicy::Detach`) is cut off from them.
    class BindingUse {
    public:
        explicit BindingUse(const InstanceCore* core) noexcept : core_(core) {
            if (core_ == nullptr) return;
            std::lock_guard<std::mutex> lock(core_->uses_mu);
            if (core_->bindings_ended) {
                refused_ = true;
            } else {
                ++core_->binding_uses;
            }
        }
        BindingUse(const BindingUse&) = delete;
        BindingUse& operator=(const BindingUse&) = delete;
        ~BindingUse() {
            if (core_ == nullptr || refused_) return;
            std::lock_guard<std::mutex> lock(core_->uses_mu);
            if (--core_->binding_uses == 0) core_->uses_cv.notify_all();
        }
        explicit operator bool() const noexcept { return !refused_; }

        static Failure refusal() { return Failure(ErrorCode::NotReady, "module instance is stopping"); }

    private:
        const InstanceCore* core_;
        bool refused_ = false;
        const InOperation here_;
    };

    void end_bindings() noexcept {
        std::unique_lock<std::mutex> lock(uses_mu);
        bindings_ended = true;
        uses_cv.wait(lock, [this] { return binding_uses == 0; });
    }

    const logos_runtime_control_binding_t* live_runtime_control() const noexcept {
        return BindingUse(this) ? runtime_control : nullptr;
    }

    const logos_invocation_context_t* current_invocation_sync() const noexcept {
        if (invocation_access.current == nullptr) return nullptr;
        const BindingUse use(this);
        if (!use) return nullptr;
        return invocation_access.current(invocation_access.state);
    }

    static Result<Caller> read_caller_from_ctx(const logos_invocation_context_t* c,
                                               bool accepts_admission_reference = false) {
        if (c == nullptr) return unexpected(Failure(ErrorCode::NotReady, "no active provider entry on this thread"));
        if (auto chk = abi_check::check_invocation_context(c); !chk) return unexpected(std::move(chk).error());
        logos_caller_view_t view{};
        const logos_result_t r = c->vtable->caller(c, &view);
        if (auto st = abi_check::read_status(r); !st) return unexpected(std::move(st).error());
        if (auto chk = abi_check::check_caller_view(view, accepts_admission_reference); !chk)
            return unexpected(std::move(chk).error());
        Caller out;
        if (view.kind == LOGOS_CALLER_MODULE) {
            out.kind = CallerKind::Module;
            out.runtime_instance.assign(text_view(view.value.module.runtime_instance_id));
            out.module_instance.emplace(text_view(view.value.module.module_instance_id));
        } else if (view.kind == LOGOS_CALLER_SYSTEM_SERVICE) {
            out.kind = CallerKind::SystemService;
            out.runtime_instance.assign(text_view(view.value.system_service));
        } else {
            out.kind = CallerKind::Admission;
            out.runtime_instance.assign(text_view(view.value.admission.target_runtime));
            std::array<std::uint8_t, 32> aid{};
            std::memcpy(aid.data(), view.value.admission.admission_id, 32);
            out.admission_id.emplace(aid);
        }
        return out;
    }

    static Result<void> publish_scoped_on_ctx(const logos_invocation_context_t* c, std::string_view event_id,
                                              std::span<const std::uint8_t> data) {
        if (c == nullptr) return unexpected(Failure(ErrorCode::NotReady, "no active provider entry on this thread"));
        if (auto chk = abi_check::check_invocation_context(c); !chk) return unexpected(std::move(chk).error());
        if (data.empty()) return unexpected(module_error("an event payload is one CBOR map"));
        std::string id(event_id);
        const logos_result_t r = c->vtable->publish(c, id.c_str(), data.data(), data.size());
        return abi_check::read_status(r);
    }
};

// The one outcome a synchronous call waits for: its handler's, or the instance's failure.
struct SyncWait {
    std::mutex mu;
    std::condition_variable cv;
    bool settled = false;
    bool serving = false;  // the waiting thread is the one that resumes the handler
    std::optional<Failure> failure;

    // Runs `store` and ends the wait, unless it has ended.
    template <class F>
    void settle(InstanceCore& core, F&& store) {
        bool wake = false;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (settled) return;
            store();
            settled = true;
            wake = serving;
            cv.notify_all();
        }
        if (wake) core.wake_resume_executor();
    }

    // [G335; SPEC INTERFACE l.1928] On the thread that resumes the instance's handlers, a wait runs what
    // is posted there meanwhile. False when the instance closed first.
    bool wait(InstanceCore& core) {
        std::unique_lock<std::mutex> lock(mu);
        if (core.on_resume_executor()) {
            serving = true;
            lock.unlock();
            core.serve_resume_executor_until([this] {
                std::lock_guard<std::mutex> inner(mu);
                return settled;
            });
            lock.lock();
            return settled;
        }
        cv.wait(lock, [this] { return settled; });
        return true;
    }
};

struct InvocationState {
    InstanceCore* core = nullptr;
    logos_provider_invocation_t* raw_inv = nullptr;           // non-null for async provider invocations
    const logos_invocation_context_t* captured_ctx = nullptr; // optional captured context for sync confined calls
    const std::string method;                                 // for the text of a caught exception
    std::shared_ptr<SyncWait> sync_wait;                      // a synchronous call of an async handler
    std::atomic<bool> panicked{false};                        // the exception was this call's own
    std::atomic<bool> completed{false};
    std::atomic<bool> runtime_cancelled{false};
    std::atomic<bool> teardown_cancelled{false};
    std::mutex cancel_mu;
    std::condition_variable cancel_cv;
    std::vector<std::shared_ptr<CompletionCell<bool>>> cancel_cells;
    std::vector<Closure> cancel_callbacks;

    // [SPEC INTERFACE §2.9.2, §2.9.3; G336] The borrow of the invocation's context: its uses in
    // progress, and whether it has ended. No use begins after the end.
    mutable std::mutex ctx_mu;
    mutable std::condition_variable ctx_cv;
    mutable std::size_t ctx_uses = 0;
    mutable bool ctx_release_due = false;
    bool ctx_ended = false;

    InvocationState(InstanceCore* c, logos_provider_invocation_t* inv = nullptr,
                    const logos_invocation_context_t* cap = nullptr, std::string m = {}) noexcept
        : core(c), raw_inv(inv), captured_ctx(cap), method(std::move(m)) {}

    // [G611, G790] What a call of a failed instance answers, whatever its handler gave: its own exception by
    // name, another's with the failed instance's text.
    Failure failed_answer() const {
        return Failure(ErrorCode::Module, panicked.load(std::memory_order_acquire) ? panic_text(method)
                                                                                   : std::string(kFailedInstanceText));
    }

    // [G611, G612] Answers a call that still waits when the instance fails. Its lane jobs then see it cancelled.
    void answer_failed() noexcept {
        catch_all([&] {
            Failure f = failed_answer();
            if (sync_wait) {
                sync_wait->settle(*core, [&] { sync_wait->failure.emplace(std::move(f)); });
            } else {
                complete_err(std::move(f));
            }
        });
        signal_cancel(/*is_teardown=*/false);
    }

    bool is_async() const noexcept { return raw_inv != nullptr; }
    bool is_completed() const noexcept { return completed.load(std::memory_order_acquire); }
    bool is_teardown_cancelled() const noexcept { return teardown_cancelled.load(std::memory_order_acquire); }

    // What was signalled, without asking the Runtime: the context is never used under `cancel_mu`.
    bool is_cancel_signalled() const noexcept {
        return is_teardown_cancelled() || runtime_cancelled.load(std::memory_order_acquire);
    }

    bool is_runtime_cancelled() const noexcept {
        if (runtime_cancelled.load(std::memory_order_acquire)) return true;
        const ContextUse use(*this);
        const logos_invocation_context_t* c = use.get();
        if (c != nullptr && abi_check::check_invocation_context(c)) return c->vtable->is_cancelled(c);
        return false;
    }

    bool is_cancelled() const noexcept { return is_teardown_cancelled() || is_runtime_cancelled(); }

    // One use of the invocation's context; `get()` is null once the borrow has ended. [IMPL] The last
    // use after the end makes the `execution_release` that was due, so a use the SDK has begun and the
    // Runtime has not admitted yet never meets a released invocation, and completion waits for nothing.
    class ContextUse {
    public:
        explicit ContextUse(const InvocationState& st) noexcept : st_(st) {
            std::lock_guard<std::mutex> lock(st_.ctx_mu);
            if (st_.ctx_ended) return;
            ++st_.ctx_uses;
            held_ = true;
        }
        ContextUse(const ContextUse&) = delete;
        ContextUse& operator=(const ContextUse&) = delete;
        ~ContextUse() {
            if (!held_) return;
            bool release = false;
            {
                std::lock_guard<std::mutex> lock(st_.ctx_mu);
                if (--st_.ctx_uses > 0 || !st_.ctx_ended) return;
                release = std::exchange(st_.ctx_release_due, false);
                st_.ctx_cv.notify_all();
            }
            if (release) st_.release_execution();
        }

        const logos_invocation_context_t* get() const noexcept {
            if (!held_) return nullptr;
            if (st_.raw_inv != nullptr) return st_.raw_inv->context;
            if (st_.captured_ctx != nullptr) return st_.captured_ctx;
            return st_.core != nullptr ? st_.core->current_invocation_sync() : nullptr;
        }

    private:
        const InvocationState& st_;
        bool held_ = false;
    };

    void release_execution() const noexcept {
        if (core != nullptr) {
            core->outstanding.release(raw_inv);
        } else {
            raw_inv->execution_release(raw_inv);
        }
    }

    // [SPEC INTERFACE §2.9.2] Once, after `complete`: no new use of the context, then the release.
    void end_execution() noexcept {
        {
            std::lock_guard<std::mutex> lock(ctx_mu);
            ctx_ended = true;
            if (ctx_uses > 0) {
                ctx_release_due = true;
                return;
            }
        }
        release_execution();
    }

    // [G336] Before a synchronous entry returns, every operation of its call on the context it
    // captured has finished, and no other begins.
    void end_entry() noexcept {
        std::unique_lock<std::mutex> lock(ctx_mu);
        ctx_ended = true;
        ctx_cv.wait(lock, [this] { return ctx_uses == 0; });
    }

    void signal_cancel(bool is_teardown) noexcept {
        if (is_teardown) {
            teardown_cancelled.store(true, std::memory_order_release);
        } else {
            runtime_cancelled.store(true, std::memory_order_release);
        }
        std::vector<std::shared_ptr<CompletionCell<bool>>> cells;
        std::vector<Closure> cbs;
        {
            std::lock_guard<std::mutex> lock(cancel_mu);
            cells.swap(cancel_cells);
            cbs.swap(cancel_callbacks);
        }
        cancel_cv.notify_all();
        for (auto& cell : cells) {
            if (cell) cell->complete(is_teardown);
        }
        for (auto& cb : cbs) {
            if (cb) run_cancel(cb);
        }
    }

    // [G611] A cancel closure's exception is its call's own, and fails the instance. Those of a failed one
    // still run, and there it changes nothing more (G790).
    void run_cancel(Closure& cb) noexcept {
        if (catch_all([&] { cb(); }) || core == nullptr || core->failed.failed()) return;
        panicked.store(true, std::memory_order_release);
        core->mark_failed_and_report(method, /*deferred=*/true);
    }

    // [SPEC INTERFACE l.2105-2111] On any thread, and never in a wait: the Runtime's cancel hook may run it.
    void on_cancel(Closure cb) noexcept {
        if (!cb) return;
        if (is_cancelled()) return run_cancel(cb);
        bool fire_now = false;
        {
            std::lock_guard<std::mutex> lock(cancel_mu);
            if (is_cancel_signalled()) {
                fire_now = true;
            } else {
                catch_all([&] { cancel_callbacks.push_back(std::move(cb)); });
            }
        }
        if (fire_now) run_cancel(cb);
    }

    bool wait_for_cancel(std::chrono::milliseconds timeout) noexcept {
        if (is_cancelled()) return true;
        {
            std::unique_lock<std::mutex> lock(cancel_mu);
            if (cancel_cv.wait_for(lock, timeout, [this] { return is_cancel_signalled(); })) return true;
        }
        return is_cancelled();
    }

    // [SPEC INTERFACE §2.9.2] Completes an async provider invocation with OK + response bytes
    // and releases execution ownership, guarded by a once-flag.
    bool complete_ok(std::vector<std::uint8_t> bytes) noexcept {
        if (raw_inv == nullptr) {
            wipe(bytes);
            return false;
        }
        if (completed.exchange(true, std::memory_order_acq_rel)) {
            wipe(bytes);
            return false;
        }
        logos_provider_invocation_t* inv = raw_inv;
        auto* box = new (std::nothrow) AsyncResponsePayload();
        if (box == nullptr) {
            wipe(bytes);
            inv->complete(inv, logos_result_t{LOGOS_ERR_MODULE, nullptr, nullptr, 0}, nullptr, 0,
                          logos_response_owner_t{});
            end_execution();
            return true;
        }
        box->response = std::move(bytes);
        const std::uint8_t* ptr = box->response.empty() ? nullptr : box->response.data();
        const std::size_t len = box->response.size();
        const logos_response_owner_t owner{box, &AsyncResponsePayload::release};
        inv->complete(inv, ok_result(), ptr, len, owner);
        end_execution();
        return true;
    }

    // [SPEC INTERFACE §2.9.2] Completes an async provider invocation with a normalized Failure
    // and releases execution ownership, guarded by a once-flag.
    bool complete_err(Failure f) noexcept {
        if (raw_inv == nullptr) return false;
        if (completed.exchange(true, std::memory_order_acq_rel)) return false;
        logos_provider_invocation_t* inv = raw_inv;
        Failure norm;
#if LOGOS_SDK_EXCEPTIONS
        try {
            norm = normalized(std::move(f));
        } catch (...) {
            norm = Failure(ErrorCode::Module);
        }
#else
        norm = normalized(std::move(f));
#endif
        auto* box = new (std::nothrow) AsyncResponsePayload();
        if (box == nullptr) {
            inv->complete(inv, logos_result_t{to_c(norm.code), nullptr, nullptr, 0}, nullptr, 0,
                          logos_response_owner_t{});
            end_execution();
            return true;
        }
        logos_result_t res{to_c(norm.code), nullptr, nullptr, 0};
        if (norm.message.has_value()) {
            box->message = std::move(*norm.message);
            res.message = box->message.c_str();
        }
        if (!norm.detail.empty()) {
            box->detail = std::move(norm.detail);
            res.detail = box->detail.data();
            res.detail_len = box->detail.size();
        }
        const logos_response_owner_t owner{box, &AsyncResponsePayload::release};
        inv->complete(inv, res, nullptr, 0, owner);
        end_execution();
        return true;
    }
};

inline void OutstandingSet::cancel_all_for_teardown() noexcept {
    for (auto& st : snapshot()) {
        if (st) st->signal_cancel(/*is_teardown=*/true);
    }
}

inline void OutstandingSet::wait_and_complete_not_ready(std::chrono::milliseconds timeout) noexcept {
    {
        std::unique_lock<std::mutex> lock(m_);
        empty_cv_.wait_for(lock, timeout, [this] { return map_.empty() && releasing_ == 0; });
    }
    for (auto& st : snapshot()) {
        if (st) st->complete_err(Failure(ErrorCode::NotReady, "module instance is stopping"));
    }
    // Every one is completed; what is left is a release in progress or one that follows a context
    // operation, which touches this set last.
    std::unique_lock<std::mutex> lock(m_);
    empty_cv_.wait(lock, [this] { return map_.empty() && releasing_ == 0; });
}

inline void InstanceCore::answer_waiting_calls() noexcept {
    if (!confined) return;
    std::vector<std::shared_ptr<InvocationState>> waiting = outstanding.snapshot();
    {
        std::lock_guard<std::mutex> lock(bridges_mu);
        waiting.insert(waiting.end(), bridges.begin(), bridges.end());
    }
    for (auto& st : waiting) {
        if (st) st->answer_failed();
    }
}

// Ends a synchronous call's borrow of its context when the entry returns (G336).
class EntryEnd {
public:
    explicit EntryEnd(InvocationState& st) noexcept : st_(st) {}
    EntryEnd(const EntryEnd&) = delete;
    EntryEnd& operator=(const EntryEnd&) = delete;
    ~EntryEnd() { st_.end_entry(); }

private:
    InvocationState& st_;
};

// Keeps a synchronous call of an async handler among the instance's waiting calls.
class BridgeEntry {
public:
    BridgeEntry(InstanceCore& core, std::shared_ptr<InvocationState> st) : core_(core), st_(std::move(st)) {
        std::lock_guard<std::mutex> lock(core_.bridges_mu);
        core_.bridges.insert(st_);
    }
    BridgeEntry(const BridgeEntry&) = delete;
    BridgeEntry& operator=(const BridgeEntry&) = delete;
    ~BridgeEntry() {
        std::lock_guard<std::mutex> lock(core_.bridges_mu);
        core_.bridges.erase(st_);
    }

private:
    InstanceCore& core_;
    std::shared_ptr<InvocationState> st_;
};

}  // namespace detail

// Awaitable returned by `Services::publish_async`, always resuming via posted resume (Fable C1).
class PublishAsyncAwaitable {
public:
    explicit PublishAsyncAwaitable(Result<void> immediate) noexcept : immediate_(std::move(immediate)) {}
    explicit PublishAsyncAwaitable(std::shared_ptr<CompletionCell<Result<void>>> cell) noexcept
        : cell_(std::move(cell)) {
        if (cell_) inner_.emplace(cell_->operator co_await());
    }

    bool await_ready() const noexcept { return !inner_.has_value() || inner_->await_ready(); }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
        if (!inner_.has_value()) return false;
        return inner_->await_suspend(h);
    }

    Result<void> await_resume() {
        if (!inner_.has_value()) return std::move(*immediate_);
        return inner_->await_resume();
    }

private:
    std::shared_ptr<CompletionCell<Result<void>>> cell_;
    std::optional<CompletionCell<Result<void>>::Awaiter> inner_;
    std::optional<Result<void>> immediate_;
};

// Awaitable returned by `Invocation::cancelled()`. Always resumes via posted resume (module thread
// in confined mode, lazy service thread in shared mode). Returns `true` if cancelled by teardown,
// `false` if cancelled by Runtime `request_cancel`.
class CancelledAwaitable {
public:
    explicit CancelledAwaitable(std::shared_ptr<detail::InvocationState> st) noexcept : state_(std::move(st)) {}

    bool await_ready() const noexcept { return !state_ || state_->is_cancelled(); }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
        if (!state_ || state_->is_cancelled()) return false;
        Executor* ex = state_->core != nullptr ? state_->core->resume_executor_ensure_started() : nullptr;
        if (ex == nullptr) return false;
        std::lock_guard<std::mutex> lock(state_->cancel_mu);
        if (state_->is_cancel_signalled()) return false;
        cell_ = std::make_shared<CompletionCell<bool>>(*ex);
        inner_.emplace(cell_->operator co_await());
        state_->cancel_cells.push_back(cell_);
        return inner_->await_suspend(h);
    }

    bool await_resume() noexcept {
        if (inner_.has_value()) return inner_->await_resume();
        return state_ ? state_->is_teardown_cancelled() : true;
    }

private:
    std::shared_ptr<detail::InvocationState> state_;
    std::shared_ptr<CompletionCell<bool>> cell_;
    std::optional<CompletionCell<bool>::Awaiter> inner_;
};

// Runtime bindings & instance services received at `_MODULE_init` (INTERFACE §2.6, §2.9.3, §5.2).
// Valid for the lifetime of the module instance until `_MODULE_destroy` returns.
class Services {
public:
    Services() noexcept = default;
    explicit Services(detail::InstanceCore* core) noexcept : core_(core) {}

    const logos_runtime_control_binding_t* runtime_control() const noexcept {
        return core_ != nullptr ? core_->live_runtime_control() : nullptr;
    }
    bool has_publish() const noexcept { return core_ != nullptr && core_->publish_fn != nullptr; }
    bool is_confined() const noexcept { return core_ != nullptr && core_->confined; }

    Poster poster() const noexcept {
        if (core_ == nullptr || !core_->confined) return Poster{};
        return Poster(core_->module_thread);
    }

    std::shared_ptr<Lane> add_lane(LaneConfig cfg) const {
        if (core_ == nullptr) return nullptr;
        return core_->add_lane(std::move(cfg));
    }

    // Launches a tracked C++20 coroutine on the instance's executor (module thread or service thread). One
    // the instance fails before does not begin (G612).
    bool spawn(Task<void> task, std::string_view method = "async_task") const noexcept {
        if (core_ == nullptr || !task) return false;
        Executor* ex = core_->resume_executor_ensure_started();
        if (ex == nullptr) return false;
        Task<void> root;
        if (!catch_all([&] { root = unless_failed(core_, std::move(task)); })) return false;
        return spawn_root(std::move(root), core_->task_tracker, *ex, &core_->failed, &detail::InstanceCore::panic_hook,
                          core_, method);
    }

    Result<void> publish_encoded(std::string_view event_id, std::span<const std::uint8_t> data) const {
        if (core_ == nullptr || core_->publish_fn == nullptr)
            return unexpected(Failure(ErrorCode::NotReady, "this instance has no publish callback"));
        if (data.empty()) return unexpected(module_error("an event payload is one CBOR map"));
        if (core_->confined && core_->publisher) {
            std::vector<std::uint8_t> copy(data.begin(), data.end());
            return core_->publisher->enqueue(std::string(event_id), std::move(copy));
        }
        std::string id(event_id);
        const detail::InstanceCore::BindingUse use(core_);
        if (!use) return unexpected(use.refusal());
        const logos_error_code_t rc = core_->publish_fn(core_->publish_user_data, id.c_str(), data.data(), data.size());
        const int code = static_cast<int>(rc);
        if (!is_allocated(code)) {
            core_->shared_publish_refusals.fetch_add(1, std::memory_order_relaxed);
            core_->shared_last_publish_refusal_code.store(static_cast<std::uint32_t>(LOGOS_ERR_MODULE),
                                                          std::memory_order_relaxed);
            return unexpected(module_error("the publish callback returned an unallocated code"));
        }
        if (code == LOGOS_OK) return {};
        core_->shared_publish_refusals.fetch_add(1, std::memory_order_relaxed);
        core_->shared_last_publish_refusal_code.store(static_cast<std::uint32_t>(code), std::memory_order_relaxed);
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

    // [G337] Async publish: in confined mode queues to the publisher thread and suspends until the
    // Runtime's publish callback returns, resuming via posted resume on the module thread.
    template <class Event>
    PublishAsyncAwaitable publish_async(std::string_view event_id, const Event& ev) const {
        auto enc = encode(ev);
        if (!enc) return PublishAsyncAwaitable(unexpected(module_error("the event payload does not match its schema")));
        if (core_ != nullptr && core_->confined && core_->publisher) {
            Executor* ex = core_->resume_executor_ensure_started();
            if (ex == nullptr) {
                wipe(*enc);
                return PublishAsyncAwaitable(unexpected(Failure(ErrorCode::NotReady, "executor closed")));
            }
            auto cell = std::make_shared<CompletionCell<Result<void>>>(*ex);
            auto q = core_->publisher->enqueue(std::string(event_id), std::move(*enc), cell);
            if (!q) return PublishAsyncAwaitable(unexpected(std::move(q).error()));
            return PublishAsyncAwaitable(std::move(cell));
        }
        auto r = publish_encoded(event_id, *enc);
        wipe(*enc);
        return PublishAsyncAwaitable(std::move(r));
    }

    Result<void> publish_scoped_encoded(std::string_view event_id, std::span<const std::uint8_t> data) const {
        if (core_ == nullptr) return unexpected(Failure(ErrorCode::NotReady, "no instance core"));
        return detail::InstanceCore::publish_scoped_on_ctx(core_->current_invocation_sync(), event_id, data);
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
        if (core_ == nullptr) return unexpected(Failure(ErrorCode::NotReady, "no instance core"));
        return detail::InstanceCore::read_caller_from_ctx(core_->current_invocation_sync(),
                                                          core_->accepts_admission_reference);
    }

    bool is_cancelled() const noexcept {
        if (core_ == nullptr) return false;
        const logos_invocation_context_t* c = core_->current_invocation_sync();
        if (c == nullptr || !abi_check::check_invocation_context(c)) return false;
        return c->vtable->is_cancelled(c);
    }

    // [G611, G612, Fable S4/P6] Reports an unrecoverable failure once via minimal prepared call.
    void report_failure(std::string_view reason) const noexcept {
        const detail::InstanceCore::BindingUse use(core_);
        if (core_ == nullptr || !use) return;
        submit_prepared_report_failure(core_->runtime_control, core_->release_set, &core_->service_thread, reason);
    }

    // [Fable S10] Defers a failure report onto the lazy service thread (for RC end callbacks).
    void report_failure_deferred(std::string_view method) const noexcept {
        if (core_ == nullptr) return;
        core_->mark_failed_and_report(method, /*deferred=*/true);
    }

    // Runtime observability counters (used by conform_probe_module and tests).
    std::uint64_t publish_refusals() const noexcept {
        if (core_ == nullptr) return 0u;
        if (core_->confined && core_->publisher) return core_->publisher->publish_refusals();
        return core_->shared_publish_refusals.load(std::memory_order_relaxed);
    }
    std::uint32_t last_publish_refusal_code() const noexcept {
        if (core_ == nullptr) return 0u;
        if (core_->confined && core_->publisher) return core_->publisher->last_publish_refusal_code();
        return core_->shared_last_publish_refusal_code.load(std::memory_order_relaxed);
    }
    std::uint64_t posts_refused() const noexcept {
        if (core_ == nullptr || !core_->module_thread) return 0u;
        return core_->module_thread->posts_refused();
    }
    std::uint64_t live_tasks() const noexcept { return core_ != nullptr ? core_->task_tracker.live_tasks() : 0u; }
    std::uint64_t invocations_outstanding() const noexcept {
        return core_ != nullptr ? core_->outstanding.count() : 0u;
    }
    std::uint64_t running_lane_jobs() const noexcept {
        return core_ != nullptr ? core_->running_lane_jobs() : 0u;
    }

    detail::InstanceCore* core_ptr() const noexcept { return core_; }

private:
    static Task<void> unless_failed(detail::InstanceCore* core, Task<void> task) {
        if (core->failed.failed()) co_return;
        co_await std::move(task);
    }

    detail::InstanceCore* core_ = nullptr;
};

// Move-only provider invocation handle (shared, confined, sync, and async).
// For async provider invocations, dropping an uncompleted `Invocation` automatically completes it
// (`NOT_READY` on teardown, `MODULE_ERROR` otherwise) and calls `execution_release` exactly once.
class Invocation {
public:
    explicit Invocation(const Services& services, const logos_invocation_context_t* captured_ctx = nullptr)
        : services_(services),
          state_(std::make_shared<detail::InvocationState>(services.core_ptr(), nullptr, captured_ctx)),
          owns_completion_(false) {}

    Invocation(const Services& services, std::shared_ptr<detail::InvocationState> state, bool owns_completion = true) noexcept
        : services_(services), state_(std::move(state)), owns_completion_(owns_completion) {}

    Invocation(const Invocation&) = delete;
    Invocation& operator=(const Invocation&) = delete;

    Invocation(Invocation&& o) noexcept
        : services_(o.services_),
          state_(std::move(o.state_)),
          owns_completion_(std::exchange(o.owns_completion_, false)) {}

    Invocation& operator=(Invocation&& o) noexcept {
        if (this != &o) {
            finalize_if_owned();
            services_ = o.services_;
            state_ = std::move(o.state_);
            owns_completion_ = std::exchange(o.owns_completion_, false);
        }
        return *this;
    }

    ~Invocation() { finalize_if_owned(); }

    const Services& services() const noexcept { return services_; }

    Result<Caller> caller() const {
        if (!state_) return services_.caller();
        const detail::InvocationState::ContextUse use(*state_);
        const bool allow_admission = state_->core != nullptr && state_->core->accepts_admission_reference;
        return detail::InstanceCore::read_caller_from_ctx(use.get(), allow_admission);
    }

    bool is_cancelled() const noexcept { return state_ ? state_->is_cancelled() : services_.is_cancelled(); }
    bool is_runtime_cancelled() const noexcept { return state_ && state_->is_runtime_cancelled(); }
    bool is_teardown_cancelled() const noexcept { return state_ && state_->is_teardown_cancelled(); }

    CancelledAwaitable cancelled() const noexcept { return CancelledAwaitable(state_); }

    void on_cancel(Closure cb) const noexcept {
        if (state_) state_->on_cancel(std::move(cb));
    }

    bool wait_for_cancel(std::chrono::milliseconds timeout) const noexcept {
        return state_ ? state_->wait_for_cancel(timeout) : false;
    }

    Result<void> publish_scoped_encoded(std::string_view event_id, std::span<const std::uint8_t> data) const {
        if (!state_) return services_.publish_scoped_encoded(event_id, data);
        const detail::InvocationState::ContextUse use(*state_);
        return detail::InstanceCore::publish_scoped_on_ctx(use.get(), event_id, data);
    }

    template <class Event>
    Result<void> publish_scoped(std::string_view event_id, const Event& ev) const {
        auto enc = encode(ev);
        if (!enc) return unexpected(module_error("the event payload does not match its schema"));
        auto r = publish_scoped_encoded(event_id, *enc);
        wipe(*enc);
        return r;
    }

    // Creates a non-owning view of the same invocation state (e.g., for lane workers).
    Invocation borrow_view() const noexcept { return Invocation(services_, state_, false); }
    const std::shared_ptr<detail::InvocationState>& state_ptr() const noexcept { return state_; }

private:
    void finalize_if_owned() noexcept {
        if (owns_completion_ && state_ && state_->is_async() && !state_->is_completed()) {
            const ErrorCode code = state_->is_teardown_cancelled() ? ErrorCode::NotReady : ErrorCode::Module;
            state_->complete_err(Failure(code, code == ErrorCode::NotReady ? "module stopping" : "invocation dropped"));
        }
    }

    Services services_;
    std::shared_ptr<detail::InvocationState> state_;
    bool owns_completion_ = false;
};

namespace detail {

// [SPEC INTERFACE §1.4.1; IMPL] What a lane job gave, on its way to the handler. Whether it is part of a marked
// payload is not known here, so the SDK erases its own of it always.
template <class Resp>
struct LaneOutcome {
    Result<Resp> result;

    template <class F>
        requires std::is_invocable_r_v<Result<Resp>, F&>
    explicit LaneOutcome(F&& f) : result(f()) {}
    explicit LaneOutcome(Failure f) : result(unexpected(std::move(f))) {}
    LaneOutcome(LaneOutcome&&) = default;
    LaneOutcome(const LaneOutcome&) = delete;
    LaneOutcome& operator=(const LaneOutcome&) = delete;
    ~LaneOutcome() { wipe_any(result); }
};

template <class Resp, class Work>
inline Task<Result<Resp>> lane_task(std::shared_ptr<Lane> lane, Invocation inv, std::string method, Work work) {
    if (!lane) co_return unexpected(module_error("null blocking lane"));
    auto st = inv.state_ptr();
    if (!st || st->core == nullptr) co_return unexpected(module_error("invocation has no instance core"));
    if (st->is_cancelled()) {
        co_return unexpected(Failure(st->is_teardown_cancelled() ? ErrorCode::NotReady : ErrorCode::Cancelled));
    }
    Executor* ex = st->core->resume_executor_ensure_started();
    if (ex == nullptr) co_return unexpected(Failure(ErrorCode::NotReady, "executor closed"));

    struct Job final : LaneJobBase {
        std::string meth;
        std::shared_ptr<detail::InvocationState> st;
        std::shared_ptr<CompletionCell<LaneOutcome<Resp>>> cell;
        Services services;
        Work fn;

        Job(std::string m, std::shared_ptr<detail::InvocationState> s,
            std::shared_ptr<CompletionCell<LaneOutcome<Resp>>> c, Services sv, Work w)
            : meth(std::move(m)), st(std::move(s)), cell(std::move(c)), services(sv), fn(std::move(w)) {}

        std::string_view method() const noexcept override { return meth; }
        bool is_cancelled() const noexcept override { return st && st->is_cancelled(); }
        void run() override {
            Invocation view(services, st, false);
            // An exception of the job is its call's own (G611).
            struct Own {
                detail::InvocationState* st;
                ~Own() {
                    if (st != nullptr) st->panicked.store(true, std::memory_order_release);
                }
            } own{st.get()};
            LaneOutcome<Resp> r([&]() -> Result<Resp> { return fn(view); });
            own.st = nullptr;
            if (st && st->core != nullptr && st->core->failed.failed()) {
                cell->complete(LaneOutcome<Resp>(st->failed_answer()));
                return;
            }
            cell->complete(std::move(r));
        }
        void reject(ErrorCode code) noexcept override { cell->complete(LaneOutcome<Resp>(Failure(code))); }
    };

    auto cell = std::make_shared<CompletionCell<LaneOutcome<Resp>>>(*ex);
    auto job = std::make_shared<Job>(std::move(method), st, cell, inv.services(), std::move(work));
    switch (lane->submit(job)) {
        case LaneSubmitStatus::Accepted: {
            LaneOutcome<Resp> out = co_await *cell;
            co_return std::move(out.result);
        }
        case LaneSubmitStatus::Refused:
            co_return unexpected(Failure(ErrorCode::NotReady, "lane queue full"));
        case LaneSubmitStatus::Cancelled:
            co_return unexpected(Failure(st->is_teardown_cancelled() ? ErrorCode::NotReady : ErrorCode::Cancelled));
        case LaneSubmitStatus::Closed:
            co_return unexpected(Failure(ErrorCode::NotReady, "lane closed"));
        case LaneSubmitStatus::Failed:
            co_return unexpected(Failure(ErrorCode::Module, std::string(kFailedInstanceText)));
    }
    co_return unexpected(module_error("unreachable lane status"));
}

}  // namespace detail

// Runs a blocking closure `work(Invocation)` on `lane` and resumes the awaiting coroutine on the
// instance's executor via `CompletionCell` (Fable R4, R5, P9, C1).
template <class Resp, class Work>
inline Task<Result<Resp>> run_on_lane(std::shared_ptr<Lane> lane, Invocation inv, std::string method, Work work) {
    auto task = detail::lane_task<Resp>(std::move(lane), std::move(inv), std::move(method), std::move(work));
    task.erase_at_end([](Result<Resp>& r) noexcept { detail::wipe_any(r); });
    return task;
}

// Copied initialization data handed to the module author's factory (INTERFACE §2.6).
struct ModuleInit {
    Services services;
    std::optional<std::string> state_dir;
    std::optional<std::vector<std::uint8_t>> configuration;
    std::optional<std::uint64_t> configuration_revision;
};

// --- Unified provider runtime internals (shared + confined + async) ------------------------------

namespace provider {

inline constexpr std::size_t kMaxConfigValueBytes = 8u * 1024u * 1024u;
inline constexpr std::size_t kMaxTypedCount = static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());

template <class Base>
struct ProviderContext {
    std::shared_ptr<detail::InstanceCore> core;  // a lane job left running may hold it longer
    Services services;
    std::unique_ptr<Base> instance;

    ProviderContext(std::shared_ptr<detail::InstanceCore> c, std::unique_ptr<Base> inst) noexcept
        : core(std::move(c)), services(core.get()), instance(std::move(inst)) {}

    FailedState& failed() noexcept { return core->failed; }
    bool is_confined() const noexcept { return core->confined; }

    // [Fable S6] Unified 5-step destroy order for BOTH shared and confined modes.
    void destroy_all() noexcept {
        if (!core) {
            guarded_destroy([&] { instance.reset(); });
            return;
        }
        // [G338, G613] Calling destroy from the instance's own confined module thread aborts.
        if (core->confined && core->module_thread) {
            LOGOS_SDK_REQUIRE(!core->module_thread->runs_on_this_thread(),
                              "destroy called on its own confined module thread");
        }
        // Step 1: request teardown cancellation for every outstanding invocation (G338).
        core->outstanding.cancel_all_for_teardown();

        // Step 2: run author's `destroy()` (on module thread in confined mode while completions &
        // publisher are still running [G437]; inline in shared mode).
        if (instance) {
            if (core->confined && core->module_thread) {
                // The flag on the module thread too: what is queued behind it there must see it.
                core->module_thread->call_sync(
                    [&] {
                        guarded_destroy([&] { instance->destroy(); });
                        core->module_gone.store(true, std::memory_order_release);
                    },
                    /*system=*/true);
            } else {
                guarded_destroy([&] { instance->destroy(); });
            }
        }
        core->module_gone.store(true, std::memory_order_release);

        // Step 3: close lanes (queued -> NOT_READY, join running workers); then wait up to 2 s
        // for any remaining outstanding invocations and complete survivors NOT_READY (G338).
        core->close_lanes();
        core->outstanding.wait_and_complete_not_ready(std::chrono::milliseconds(2000));

        // Step 4: sweep remaining releases (one-releaser-per-entry, Fable S7), join SDK threads
        // (publisher drains every queued event before joining [destroy_order], then module thread,
        // then lazy service thread), then destroy all still-suspended coroutine frames (Fable S9).
        if (core->release_set) core->release_set->sweep_all();
        if (core->confined) {
            if (core->publisher) core->publisher->drain_and_close();
            if (core->module_thread) core->module_thread->close();
        }
        core->service_thread.close();
        core->end_bindings();
        // Sweep once more in case a completion arrived just before service thread joined.
        if (core->release_set) core->release_set->sweep_all();
        // [S1-C3] Unregister the Runtime Control subscription-end hub and retry any failed
        // unsubscriptions after the final sweep and before the module context is destroyed.
        core->close_rc_sub_hub();
        core->task_tracker.destroy_all();

        // Step 5: destroy the module value itself (nothing of the SDK's runs during destructor).
        guarded_destroy([&] { instance.reset(); });
    }
};

// Backwards-compatible alias for C3 generated code.
template <class Base>
using SharedContext = ProviderContext<Base>;

// [G611, G612, Fable S4/P6] Guarded entry execution reporting the first caught exception once.
template <class Base, class F>
    requires std::is_invocable_r_v<logos_result_t, F&>
inline logos_result_t guarded_report(ProviderContext<Base>& ctx, std::string_view method, F&& body) noexcept {
    if (ctx.core->failed.failed()) return text_result(ErrorCode::Module, {kFailedInstanceText});
    const ::logos::sdk::detail::GuardedScope in_guarded;
#if LOGOS_SDK_EXCEPTIONS
    try {
        return body();
    } catch (...) {
    }
    const ::logos::sdk::detail::PanicText reason(method);
    ctx.core->mark_failed_and_report(method, /*deferred=*/false);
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
    const WipeAtEnd wipe_env(*env, true);
    if (!env->is(cbor::Kind::Map) || env->entries().size() != 3)
        return unexpected(Failure(ErrorCode::InvalidParams, "the configuration input is not one"));
    const cbor::Value* commitment = env->find("schema_commitment");
    const cbor::Value* value = env->find("value");
    const cbor::Value* revision = env->find("value_revision");
    if (commitment == nullptr || value == nullptr || revision == nullptr || !commitment->is(cbor::Kind::Map) ||
        !value->is(cbor::Kind::Bytes) || !revision->is(cbor::Kind::Uint)) {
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
    if (!valid_commitment || data.empty() || data.size() > kMaxConfigValueBytes)
        return unexpected(Failure(ErrorCode::InvalidParams, "the configuration input is not one"));
    if (std::memcmp(got_root, expected.schema_root.data(), 32) != 0 ||
        std::memcmp(got_sub, expected.subtree_root.data(), 32) != 0) {
        return unexpected(Failure(ErrorCode::VersionMismatch, "the configuration is for another configuration schema"));
    }
    auto v = decode_payload(data);
    env->wipe_tree();
    if (!v) return unexpected(to_failure(v.error()));
    const WipeAtEnd wipe_v(*v, true);
    std::vector<cbor::Value> path;
    if (!schema::validate(root_at, *v, path, false)) {
        Failure f(ErrorCode::InvalidParams);
        f.detail = invalid_params_detail(InvalidParamsReason::ConfigurationSchemaMismatch, path);
        return unexpected(std::move(f));
    }
    return std::pair<cbor::Value, std::uint64_t>{std::move(*v), rev};
}

inline ModuleInit copy_init_input(const logos_module_init_input_t& input, detail::InstanceCore* core) {
    ModuleInit init;
    init.services = Services(core);
    if (input.state_dir != nullptr) init.state_dir.emplace(input.state_dir);
    if (input.configuration_cbor != nullptr && input.configuration_cbor_len > 0) {
        init.configuration.emplace(input.configuration_cbor, input.configuration_cbor + input.configuration_cbor_len);
    }
    return init;
}

// Runs `create`, on the module thread of a confined instance, and hands the instance to the host in
// `*out_context`.
// [SPEC INTERFACE l.1606-1607] When it fails, throws or starts nothing, what it opened and started is released
// before this returns, in destroy's order: the context is there before `create` runs, so every failure after
// it has the one teardown.
template <class Base, class CreateFn>
inline logos_result_t create_instance(std::shared_ptr<detail::InstanceCore> core, logos_module_context_t** out_context,
                                      CreateFn&& create_fn) {
    struct Teardown {
        void operator()(ProviderContext<Base>* ctx) const noexcept {
            ctx->destroy_all();
            catch_all([&] { delete ctx; });
        }
    };
    std::unique_ptr<ProviderContext<Base>, Teardown> ctx(new (std::nothrow)
                                                             ProviderContext<Base>(std::move(core), nullptr));
    if (ctx == nullptr) return failure_result(module_error("out of memory for the module context"));
    if (!ctx->core->start_confined()) return failure_result(module_error("failed to start confined module threads"));
    Result<std::unique_ptr<Base>> inst = unexpected(module_error("init did not run"));
    bool panicked = false;
    const auto create = [&] { panicked = !catch_all([&] { inst = create_fn(); }); };
    if (ctx->is_confined()) {
        ctx->core->module_thread->call_sync(create, /*system=*/true);
    } else {
        create();
    }
    if (panicked || !inst || !*inst) {
        ctx.reset();
        if (panicked) {
            detail::note_caught("init", "init fails");
            return text_result(ErrorCode::Module, {"panic in `init`"});
        }
        return failure_result(!inst ? std::move(inst).error() : module_error("create returned null instance"));
    }
    ctx->instance = std::move(*inst);
    *out_context = reinterpret_cast<logos_module_context_t*>(ctx.release());
    return ok_result();
}

template <class Base, class CreateFn>
inline logos_result_t init_unconfigured_impl(
    const logos_module_init_input_t* input, logos_module_context_t** out_context, bool declares_events, bool confined,
    CreateFn&& create_fn, std::optional<std::array<std::uint8_t, 32>> expected_rc_schema_root = std::nullopt,
    bool accepts_admission_reference = false) noexcept {
    clear_last_failure();
    if (out_context == nullptr) return failure_result(module_error("null out_context"));
    *out_context = nullptr;
    (void)install_terminate_handler();
    return guarded_init([&]() -> logos_result_t {
        if (auto chk = abi_check::check_init_input(input, declares_events, expected_rc_schema_root); !chk)
            return failure_result(std::move(chk).error());
        if (input->configuration_cbor != nullptr)
            return failure_result(Failure(ErrorCode::InvalidParams, "the module declares no configuration"));
        auto core = std::make_shared<detail::InstanceCore>(*input, confined, accepts_admission_reference);
        const ModuleInit init = copy_init_input(*input, core.get());
        return create_instance<Base>(std::move(core), out_context, [&] { return create_fn(init); });
    });
}

template <class Base, class ConfigT, class CreateFn>
inline logos_result_t init_configured_impl(
    const logos_module_init_input_t* input, logos_module_context_t** out_context, bool declares_events, bool confined,
    const ConfigurationRoots& roots, schema::At root_at, CreateFn&& create_fn,
    std::optional<std::array<std::uint8_t, 32>> expected_rc_schema_root = std::nullopt,
    bool accepts_admission_reference = false) noexcept {
    clear_last_failure();
    if (out_context == nullptr) return failure_result(module_error("null out_context"));
    *out_context = nullptr;
    (void)install_terminate_handler();
    return guarded_init([&]() -> logos_result_t {
        if (auto chk = abi_check::check_init_input(input, declares_events, expected_rc_schema_root); !chk)
            return failure_result(std::move(chk).error());
        auto core = std::make_shared<detail::InstanceCore>(*input, confined, accepts_admission_reference);
        ModuleInit init = copy_init_input(*input, core.get());
        if (!init.configuration.has_value())
            return failure_result(Failure(ErrorCode::InvalidParams, "the module declares a configuration"));
        const WipeAtEnd<std::vector<std::uint8_t>> wipe_bytes(*init.configuration, true);
        auto checked = check_configuration_input(*init.configuration, roots, root_at);
        if (!checked) return failure_result(std::move(checked).error());
        init.configuration_revision = checked->second;
        const WipeAtEnd wipe_checked(checked->first, true);
        ConfigT cfg = from_checked<ConfigT>(checked->first, true);
        const WipeAtEnd<ConfigT> wipe_cfg(cfg, true);
        checked->first.wipe_tree();
        return create_instance<Base>(std::move(core), out_context, [&] { return create_fn(init, cfg); });
    });
}

template <class Base, class CreateFn>
inline logos_result_t shared_init_unconfigured(const logos_module_init_input_t* input,
                                               logos_module_context_t** out_context, bool declares_events,
                                               const std::array<std::uint8_t, 32>& expected_rc_schema_root,
                                               bool accepts_admission_reference, CreateFn&& create_fn) noexcept {
    return init_unconfigured_impl<Base>(input, out_context, declares_events, /*confined=*/false,
                                        std::forward<CreateFn>(create_fn), expected_rc_schema_root,
                                        accepts_admission_reference);
}

template <class Base, class ConfigT, class CreateFn>
inline logos_result_t shared_init_configured(const logos_module_init_input_t* input,
                                             logos_module_context_t** out_context, bool declares_events,
                                             const std::array<std::uint8_t, 32>& expected_rc_schema_root,
                                             bool accepts_admission_reference, const ConfigurationRoots& roots,
                                             schema::At root_at, CreateFn&& create_fn) noexcept {
    return init_configured_impl<Base, ConfigT>(input, out_context, declares_events, /*confined=*/false, roots, root_at,
                                               std::forward<CreateFn>(create_fn), expected_rc_schema_root,
                                               accepts_admission_reference);
}

template <class Base, class CreateFn>
inline logos_result_t confined_init_unconfigured(const logos_module_init_input_t* input,
                                                 logos_module_context_t** out_context, bool declares_events,
                                                 const std::array<std::uint8_t, 32>& expected_rc_schema_root,
                                                 bool accepts_admission_reference, CreateFn&& create_fn) noexcept {
    return init_unconfigured_impl<Base>(input, out_context, declares_events, /*confined=*/true,
                                        std::forward<CreateFn>(create_fn), expected_rc_schema_root,
                                        accepts_admission_reference);
}

template <class Base, class ConfigT, class CreateFn>
inline logos_result_t confined_init_configured(const logos_module_init_input_t* input,
                                               logos_module_context_t** out_context, bool declares_events,
                                               const std::array<std::uint8_t, 32>& expected_rc_schema_root,
                                               bool accepts_admission_reference, const ConfigurationRoots& roots,
                                               schema::At root_at, CreateFn&& create_fn) noexcept {
    return init_configured_impl<Base, ConfigT>(input, out_context, declares_events, /*confined=*/true, roots, root_at,
                                               std::forward<CreateFn>(create_fn), expected_rc_schema_root,
                                               accepts_admission_reference);
}

// What a call answers whose handler never ran on the module thread: the instance failed before its
// turn came [G612], or it is stopping.
inline Failure not_run_failure(const detail::InstanceCore& core) {
    if (core.failed.failed()) return Failure(ErrorCode::Module, std::string(kFailedInstanceText));
    return Failure(ErrorCode::NotReady, "module instance is stopping");
}

template <class Base, class ConfigT>
inline logos_result_t shared_apply_configuration(logos_module_context_t* module, const std::uint8_t* cfg_cbor,
                                                 std::size_t cfg_len, const ConfigurationRoots& roots,
                                                 schema::At root_at) noexcept {
    clear_last_failure();
    if (module == nullptr) return failure_result(module_error("null module context"));
    auto* ctx = reinterpret_cast<ProviderContext<Base>*>(module);
    return guarded_report(*ctx, "apply_configuration", [&]() -> logos_result_t {
        if (auto chk = abi_check::check_configuration_bytes(cfg_cbor, cfg_len, true); !chk)
            return failure_result(std::move(chk).error());
        auto checked = check_configuration_input(bytes_view(cfg_cbor, cfg_len), roots, root_at);
        if (!checked) return failure_result(std::move(checked).error());
        const WipeAtEnd wipe_checked(checked->first, true);
        ConfigT cfg = from_checked<ConfigT>(checked->first, true);
        const WipeAtEnd<ConfigT> wipe_cfg(cfg, true);
        checked->first.wipe_tree();
        Result<void> r;
        if (ctx->core->confined && ctx->core->module_thread) {
            bool panicked = false;
            const bool ran = ctx->core->module_thread->call_sync([&] {
                if (!catch_all([&] { r = ctx->instance->apply_configuration(cfg); })) panicked = true;
            });
            if (panicked) {
                const detail::PanicText reason("apply_configuration");
                ctx->core->mark_failed_and_report("apply_configuration");
                return text_result(ErrorCode::Module, {reason.view()});
            }
            if (!ran) return failure_result(not_run_failure(*ctx->core));
        } else {
            r = ctx->instance->apply_configuration(cfg);
        }
        if (!r) return failure_result(std::move(r).error());
        return ok_result();
    });
}

template <class Base>
inline void shared_destroy(logos_module_context_t* module) noexcept {
    const ::logos::sdk::detail::GuardedScope guarded;
    clear_last_failure();
    if (module == nullptr) return;
    auto* ctx = reinterpret_cast<ProviderContext<Base>*>(module);
    ctx->destroy_all();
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
    auto* ctx = reinterpret_cast<ProviderContext<Base>*>(module);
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

// Encodes and validates a handler's response into canonical CBOR bytes.
template <class Resp>
inline Result<std::vector<std::uint8_t>> encode_checked_bytes(const Resp& resp, schema::At resp_at,
                                                              bool sensitive_resp) {
    std::vector<std::uint8_t> out = encode_unchecked(resp, true);
    EraseUnfinished unfinished(out);
    cbor::DecodeOptions o;
    o.keep_invalid_utf8 = true;
    auto rv = cbor::decode(out, o);
    if (!rv) return unexpected(module_error("the response does not match its schema"));
    const WipeAtEnd wipe_rv(*rv, true);
    std::vector<cbor::Value> rpath;
    if (!schema::validate(resp_at, *rv, rpath, sensitive_resp))
        return unexpected(module_error("the response does not match its schema"));
    unfinished.finished();
    return out;
}

// Invokes a sync handler directly (shared) or on the module thread (confined). A marked response is in
// one named result, the caller's own by NRVO, and the handler's is wiped once moved from (§1.4.1). The
// result of a call whose instance failed meanwhile is replaced (G790).
template <class Req, class Resp, class Base, class CallHandler>
inline Result<Resp> invoke_sync_handler(ProviderContext<Base>& ctx, std::string_view method, const Req& req,
                                        CallHandler&& call_handler, bool sensitive_resp = false) {
    Result<Resp> resp = unexpected(Failure(ErrorCode::NotReady, "module instance is stopping"));
    const auto run = [&](Invocation& inv) {
        Result<Resp> r = call_handler(inv, req);
        const WipeAtEnd<Result<Resp>> wipe_r(r, sensitive_resp);
        resp = std::move(r);
    };
    const logos_invocation_context_t* cap = ctx.core->current_invocation_sync();
    if (auto adm = abi_check::check_admission_caller_allowed(cap, ctx.core->accepts_admission_reference); !adm)
        return unexpected(std::move(adm).error());
    const auto st = std::make_shared<detail::InvocationState>(ctx.core.get(), nullptr, cap, std::string(method));
    const detail::EntryEnd end(*st);
    if (ctx.core->confined && ctx.core->module_thread) {
        bool panicked = false;
        const bool ran = ctx.core->module_thread->call_sync([&] {
            Invocation inv(ctx.services, st, /*owns_completion=*/false);
            if (!catch_all([&] { run(inv); })) panicked = true;
        });
        if (panicked) {
#if LOGOS_SDK_EXCEPTIONS
            throw int(1);  // caught by outer `guarded_report` with exact method name
#else
            resp = unexpected(module_error("panic"));
#endif
        }
        if (!ran) resp = unexpected(not_run_failure(*ctx.core));
    } else {
        Invocation inv(ctx.services, st, /*owns_completion=*/false);
        run(inv);
    }
    if (ctx.core->failed.failed()) {
        if (sensitive_resp) wipe_typed(resp);
        resp = unexpected(st->failed_answer());
    }
    return resp;
}

// Validates request bytes, invokes sync handler (on module thread when confined), encodes and validates response.
template <class Req, class Resp, class Base, class CallHandler>
inline Result<std::vector<std::uint8_t>> dispatch_method(ProviderContext<Base>& ctx, std::string_view method,
                                                         schema::At req_at, schema::At resp_at, bool sensitive_req,
                                                         bool sensitive_resp, std::span<const std::uint8_t> params,
                                                         CallHandler&& call_handler) {
    auto v = decode_payload(params);
    if (!v) return unexpected(to_failure(v.error()));
    const WipeAtEnd wipe_v(*v, true);
    std::vector<cbor::Value> path;
    if (!schema::validate(req_at, *v, path, sensitive_req)) {
        Failure f(ErrorCode::InvalidParams);
        f.detail = invalid_params_detail(InvalidParamsReason::SchemaMismatch, path);
        return unexpected(std::move(f));
    }
    Req req = from_checked<Req>(*v, sensitive_req);
    const WipeAtEnd<Req> wipe_req(req, sensitive_req);
    v->wipe_tree();
    Result<Resp> resp = invoke_sync_handler<Req, Resp>(ctx, method, req, call_handler, sensitive_resp);
    const WipeAtEnd<Result<Resp>> wipe_resp(resp, sensitive_resp);
    if (!resp) return unexpected(std::move(resp).error());
    return encode_checked_bytes(*resp, resp_at, sensitive_resp);
}

// --- Async Provider (`_MODULE_async_api`) helpers (INTERFACE §2.9.2, G338, Fable C1/S9) ----------

// Moves a handler's result into `out`, and erases what the move left in the task when it is marked.
template <class Resp>
inline Task<void> await_handler(Task<Result<Resp>> task, Result<Resp>& out, bool marked) {
    Result<Resp> r = co_await task.by_reference();
    const WipeAtEnd<Result<Resp>> wipe_r(r, marked);
    out = std::move(r);
    if (marked && task.value() != nullptr) wipe_typed(*task.value());
}

// Free coroutine function (parameters copied into coroutine frame — never a capturing lambda!).
template <class Req, class Resp, class Base, class CallAsync>
inline Task<void> run_async_handler_task(ProviderContext<Base>* ctx, std::shared_ptr<detail::InvocationState> st,
                                         std::string method, schema::At resp_at, bool sensitive_req,
                                         bool sensitive_resp, Req req, CallAsync call_async) {
    const WipeAtEnd<Req> wipe_req(req, sensitive_req);  // moved from, but its own buffers may keep bytes
    struct CompletionGuard {
        std::shared_ptr<detail::InvocationState> st;
        ~CompletionGuard() {
            if (st && st->is_async() && !st->is_completed()) {
                const ErrorCode code = st->is_teardown_cancelled() ? ErrorCode::NotReady : ErrorCode::Module;
                st->complete_err(
                    Failure(code, code == ErrorCode::NotReady ? "module stopping" : "invocation dropped"));
            }
        }
    } guard{st};
    // [plan §3.4 l.797, G612] The handler does not begin when the instance failed since the post.
    if (ctx->core->failed.failed()) {
        st->complete_err(Failure(ErrorCode::Module, std::string(kFailedInstanceText)));
        co_return;
    }

    Invocation inv(ctx->services, st, /*owns_completion=*/false);
    Result<Resp> res = unexpected(module_error("handler did not finish"));
    const WipeAtEnd<Result<Resp>> wipe_res(res, sensitive_resp);
#if LOGOS_SDK_EXCEPTIONS
    try {
        co_await await_handler(call_async(*ctx->instance, std::move(inv), std::move(req)), res, sensitive_resp);
    } catch (...) {
        const detail::PanicText reason(method);
        st->panicked.store(true, std::memory_order_release);
        ctx->core->mark_failed_and_report(method, /*deferred=*/false);
        st->complete_err(Failure(ErrorCode::Module, std::string(reason.view())));
        co_return;
    }
#else
    (void)method;
    co_await await_handler(call_async(*ctx->instance, std::move(inv), std::move(req)), res, sensitive_resp);
#endif
    if (ctx->core->failed.failed()) {
        st->complete_err(st->failed_answer());
        co_return;
    }
    if (!res) {
        st->complete_err(std::move(res).error());
        co_return;
    }
    auto encoded = encode_checked_bytes(*res, resp_at, sensitive_resp);
    if (!encoded) {
        st->complete_err(std::move(encoded).error());
        co_return;
    }
    st->complete_ok(std::move(*encoded));
}

// Dispatches an async provider invocation for a known method into a tracked C++20 coroutine.
template <class Req, class Resp, class Base, class CallAsync>
inline void async_dispatch_method(ProviderContext<Base>& ctx, std::shared_ptr<detail::InvocationState> st,
                                  std::string_view method, schema::At req_at, schema::At resp_at, bool sensitive_req,
                                  bool sensitive_resp, std::span<const std::uint8_t> params, CallAsync call_async) {
    auto v = decode_payload(params);
    if (!v) {
        st->complete_err(to_failure(v.error()));
        return;
    }
    const WipeAtEnd wipe_v(*v, true);
    std::vector<cbor::Value> path;
    if (!schema::validate(req_at, *v, path, sensitive_req)) {
        Failure f(ErrorCode::InvalidParams);
        f.detail = invalid_params_detail(InvalidParamsReason::SchemaMismatch, path);
        st->complete_err(std::move(f));
        return;
    }
    Req req = from_checked<Req>(*v, sensitive_req);
    const WipeAtEnd<Req> wipe_req(req, sensitive_req);
    v->wipe_tree();
    Executor* ex = ctx.core->resume_executor_ensure_started();
    if (ex == nullptr) {
        st->complete_err(Failure(ErrorCode::NotReady, "module instance is stopping"));
        return;
    }
    Task<void> t = run_async_handler_task<Req, Resp>(&ctx, st, std::string(method), resp_at, sensitive_req,
                                                     sensitive_resp, std::move(req), std::move(call_async));
    if (!spawn_root(std::move(t), ctx.core->task_tracker, *ex, &ctx.core->failed, &detail::InstanceCore::panic_hook,
                    ctx.core.get(), method)) {
        st->complete_err(Failure(ErrorCode::NotReady, "module instance is stopping"));
    }
}

// Runs an async `Task<Result<Resp>>` handler synchronously (for `_MODULE_dispatch` and `_CALL_*`
// on modules generated with `--async-api`).
template <class Req, class Resp, class Base, class CallAsync>
inline Task<void> run_sync_bridge_task(ProviderContext<Base>* ctx, std::shared_ptr<detail::InvocationState> st,
                                       std::string method, Req req, CallAsync call_async,
                                       std::shared_ptr<Result<Resp>> out, bool sensitive_req, bool sensitive_resp) {
    const WipeAtEnd<Req> wipe_req(req, sensitive_req);
    if (ctx->core->failed.failed()) {  // as in `run_async_handler_task`
        st->sync_wait->settle(*ctx->core, [&] {
            *out = unexpected(Failure(ErrorCode::Module, std::string(kFailedInstanceText)));
        });
        co_return;
    }
    Invocation inv(ctx->services, st, /*owns_completion=*/false);
    Result<Resp> r = unexpected(module_error("handler did not finish"));
    const WipeAtEnd<Result<Resp>> wipe_r(r, sensitive_resp);
#if LOGOS_SDK_EXCEPTIONS
    try {
        co_await await_handler(call_async(*ctx->instance, std::move(inv), std::move(req)), r, sensitive_resp);
    } catch (...) {
        const detail::PanicText reason(method);
        st->panicked.store(true, std::memory_order_release);
        ctx->core->mark_failed_and_report(method, /*deferred=*/false);
        r = unexpected(Failure(ErrorCode::Module, std::string(reason.view())));
    }
#else
    (void)method;
    co_await await_handler(call_async(*ctx->instance, std::move(inv), std::move(req)), r, sensitive_resp);
#endif
    if (ctx->core->failed.failed()) {
        if (sensitive_resp) wipe_typed(r);
        r = unexpected(st->failed_answer());
    }
    st->sync_wait->settle(*ctx->core, [&] { *out = std::move(r); });
}

template <class Req, class Resp, class Base, class CallAsync>
inline Result<Resp> sync_call_async_handler(ProviderContext<Base>& ctx, std::string_view method, Req req,
                                            CallAsync call_async, bool sensitive_req = false,
                                            bool sensitive_resp = false) {
    const WipeAtEnd<Req> wipe_req(req, sensitive_req);
    Executor* ex = ctx.core->resume_executor_ensure_started();
    if (ex == nullptr) return unexpected(Failure(ErrorCode::NotReady, "module instance is stopping"));
    const logos_invocation_context_t* cap = ctx.core->current_invocation_sync();
    if (auto adm = abi_check::check_admission_caller_allowed(cap, ctx.core->accepts_admission_reference); !adm)
        return unexpected(std::move(adm).error());
    auto st = std::make_shared<detail::InvocationState>(ctx.core.get(), nullptr, cap, std::string(method));
    st->sync_wait = std::make_shared<detail::SyncWait>();
    const detail::EntryEnd end(*st);
    const detail::BridgeEntry bridge(*ctx.core, st);
    // A failure recorded before the entry above is seen here; a later one answers it.
    if (ctx.core->failed.failed()) return unexpected(Failure(ErrorCode::Module, std::string(kFailedInstanceText)));
    auto out = std::make_shared<Result<Resp>>(unexpected(Failure(ErrorCode::NotReady, "module instance is stopping")));
    Task<void> t = run_sync_bridge_task<Req, Resp>(&ctx, st, std::string(method), std::move(req), std::move(call_async),
                                                   out, sensitive_req, sensitive_resp);
    if (!spawn_root(std::move(t), ctx.core->task_tracker, *ex, &ctx.core->failed, &detail::InstanceCore::panic_hook,
                    ctx.core.get(), method)) {
        return unexpected(Failure(ErrorCode::NotReady, "module instance is stopping"));
    }
    if (!st->sync_wait->wait(*ctx.core)) {
        return unexpected(Failure(ErrorCode::NotReady, "module instance is stopping"));
    }
    if (st->sync_wait->failure) return unexpected(std::move(*st->sync_wait->failure));
    const WipeAtEnd<Result<Resp>> wipe_out(*out, sensitive_resp);
    return std::move(*out);
}

template <class Req, class Resp, class Base, class CallAsync>
inline Result<std::vector<std::uint8_t>> dispatch_async_method_sync(ProviderContext<Base>& ctx, std::string_view method,
                                                                    schema::At req_at, schema::At resp_at,
                                                                    bool sensitive_req, bool sensitive_resp,
                                                                    std::span<const std::uint8_t> params,
                                                                    CallAsync call_async) {
    auto v = decode_payload(params);
    if (!v) return unexpected(to_failure(v.error()));
    const WipeAtEnd wipe_v(*v, true);
    std::vector<cbor::Value> path;
    if (!schema::validate(req_at, *v, path, sensitive_req)) {
        Failure f(ErrorCode::InvalidParams);
        f.detail = invalid_params_detail(InvalidParamsReason::SchemaMismatch, path);
        return unexpected(std::move(f));
    }
    Req req = from_checked<Req>(*v, sensitive_req);
    const WipeAtEnd<Req> wipe_req(req, sensitive_req);
    v->wipe_tree();
    auto resp = sync_call_async_handler<Req, Resp>(ctx, method, std::move(req), std::move(call_async), sensitive_req,
                                                   sensitive_resp);
    const WipeAtEnd<Result<Resp>> wipe_resp(resp, sensitive_resp);
    if (!resp) return unexpected(std::move(resp).error());
    return encode_checked_bytes(*resp, resp_at, sensitive_resp);
}

// Entry point for `logos_async_provider_api_t::submit`.
template <class Base, class AsyncRouteFn>
inline void async_submit(logos_module_context_t* module, logos_provider_invocation_t* raw_inv,
                         AsyncRouteFn&& route_fn) noexcept {
    const ::logos::sdk::detail::GuardedScope guarded;
    clear_last_failure();
    abi_check::check_provider_invocation(raw_inv);
    LOGOS_SDK_REQUIRE(module != nullptr, "async_provider: null module context");
    auto* ctx = reinterpret_cast<ProviderContext<Base>*>(module);
    std::shared_ptr<detail::InvocationState> st;
    if (!catch_all([&] {
            st = std::make_shared<detail::InvocationState>(ctx->core.get(), raw_inv, nullptr,
                                                           std::string(raw_inv->method));
            ctx->core->outstanding.insert(raw_inv, st);
        })) {
        raw_inv->complete(raw_inv, logos_result_t{LOGOS_ERR_MODULE, nullptr, nullptr, 0}, nullptr, 0,
                          logos_response_owner_t{});
        raw_inv->execution_release(raw_inv);
        return;
    }
    if (ctx->core->failed.failed()) {
        st->complete_err(Failure(ErrorCode::Module, std::string(kFailedInstanceText)));
        return;
    }
    if (st->is_runtime_cancelled()) {
        st->complete_err(Failure(ErrorCode::Cancelled, "invocation was already cancelled"));
        return;
    }
    if (auto adm = abi_check::check_admission_caller_allowed(raw_inv->context, ctx->core->accepts_admission_reference);
        !adm) {
        st->complete_err(std::move(adm).error());
        return;
    }
    const std::string_view bare(raw_inv->method);
    const bool ok = catch_all([&] { route_fn(*ctx, st, bare, bytes_view(raw_inv->params_cbor, raw_inv->params_cbor_len)); });
    if (!ok) {
        const detail::PanicText reason(bare);
        st->panicked.store(true, std::memory_order_release);
        ctx->core->mark_failed_and_report(bare, /*deferred=*/false);
        st->complete_err(Failure(ErrorCode::Module, std::string(reason.view())));
    }
}

// Entry point for `logos_async_provider_api_t::request_cancel`.
template <class Base>
inline void async_request_cancel(logos_module_context_t* module, logos_provider_invocation_t* raw_inv) noexcept {
    const ::logos::sdk::detail::GuardedScope guarded;
    clear_last_failure();
    if (module == nullptr || raw_inv == nullptr) return;
    auto* ctx = reinterpret_cast<ProviderContext<Base>*>(module);
    if (auto st = ctx->core->outstanding.find(raw_inv)) {
        st->signal_cancel(/*is_teardown=*/false);
    }
    ctx->core->sweep_lanes_cancelled();
}

// Encodes and validates a handler's response into a checked `cbor::Value` for typed `_CALL_` outputs.
template <class Resp>
inline Result<cbor::Value> encode_checked_value(const Resp& resp, schema::At resp_at, bool sensitive_resp) {
    std::vector<std::uint8_t> out = encode_unchecked(resp, true);
    const WipeAtEnd wipe_out(out, true);
    cbor::DecodeOptions o;
    o.keep_invalid_utf8 = true;
    auto rv = cbor::decode(out, o);
    if (!rv) return unexpected(module_error("the response does not match its schema"));
    const WipeAtEnd wipe_rv(*rv, true);  // moved from, when it is what is returned
    std::vector<cbor::Value> rpath;
    if (!schema::validate(resp_at, *rv, rpath, sensitive_resp))
        return unexpected(module_error("the response does not match its schema"));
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

// [SPEC INTERFACE §1.4.1, G276] A conversion of C inputs that does not finish, for a refused part or an
// allocation that throws, erases what it has built. So a step builds in `*f.dst`, never beside it.
inline Result<cbor::Value> run_c_in(CInStep root_step, const void* src, std::size_t depth = 0) {
    cbor::Value root;
    EraseUnfinished erase(root);
    std::vector<CInFrame> stack;
    stack.push_back(CInFrame{root_step, src, &root, depth, 0, 0, 0, nullptr, nullptr});
    while (!stack.empty()) {
        CInFrame child{};
        auto more = stack.back().step(stack.back(), child);
        if (!more) return unexpected(std::move(more).error());
        if (*more)
            stack.push_back(child);
        else
            stack.pop_back();
    }
    erase.finished();
    return root;
}

inline Result<void> run_c_in_into(CInStep root_step, const void* src, cbor::Value& dst, std::size_t depth = 0) {
    EraseUnfinished erase(dst);
    std::vector<CInFrame> stack;
    stack.push_back(CInFrame{root_step, src, &dst, depth, 0, 0, 0, nullptr, nullptr});
    while (!stack.empty()) {
        CInFrame child{};
        auto more = stack.back().step(stack.back(), child);
        if (!more) return unexpected(std::move(more).error());
        if (*more)
            stack.push_back(child);
        else
            stack.pop_back();
    }
    erase.finished();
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
    *f.dst = cbor::Value::map({});
    auto& es = f.dst->entries();
    es.reserve(4);
    for (const auto& [key, text] : {std::pair{"commitment_model", s.commitment_model},
                                    std::pair{"hash_profile", s.hash_profile}, std::pair{"hash_suite", s.hash_suite}}) {
        es.push_back(cbor::Entry{cbor::Value::text(key), cbor::Value{}});
        auto t = c_in_text(text);
        if (!t) return unexpected(std::move(t).error());
        es.back().value = std::move(*t);
    }
    es.push_back(
        cbor::Entry{cbor::Value::text("schema_root"), cbor::Value::bytes(std::span<const std::uint8_t>(s.schema_root, 32))});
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

inline Result<bool> c_in_logos_value_commitment_t(CInFrame& f, CInFrame&) {
    if (auto d = check_convert_depth(f.depth); !d) return unexpected(std::move(d).error());
    const auto& s = *static_cast<const logos_value_commitment_t*>(f.src);
    *f.dst = cbor::Value::map({});
    auto& es = f.dst->entries();
    es.reserve(2);
    es.push_back(
        cbor::Entry{cbor::Value::text("value_root"), cbor::Value::bytes(std::span<const std::uint8_t>(s.value_root, 32))});
    es.push_back(cbor::Entry{cbor::Value::text("schema_subtree_root"),
                             cbor::Value::bytes(std::span<const std::uint8_t>(s.schema_subtree_root, 32))});
    return false;
}

inline Result<bool> c_out_logos_value_commitment_t(CallArena&, COutFrame& f, COutFrame&) {
    auto& d = *static_cast<logos_value_commitment_t*>(f.dst);
    std::memcpy(d.schema_subtree_root, f.v->find("schema_subtree_root")->data().data(), 32);
    std::memcpy(d.value_root, f.v->find("value_root")->data().data(), 32);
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
    *f.dst = cbor::Value::map({});
    auto& es = f.dst->entries();
    es.reserve(2);
    es.push_back(cbor::Entry{cbor::Value::text("reason"), cbor::Value{}});
    if (auto r = run_c_in_into(&c_in_logos_invalid_params_reason_t, &s.reason, es.back().value, f.depth + 1); !r)
        return unexpected(std::move(r).error());
    if (s.has_path) {
        if (auto d = check_convert_depth(f.depth + 1); !d) return unexpected(std::move(d).error());
        auto n = c_in_counted(s.path, s.path_count);
        if (!n) return unexpected(std::move(n).error());
        es.push_back(cbor::Entry{cbor::Value::text("path"), cbor::Value::array(std::vector<cbor::Value>(*n))});
        auto& segs = es.back().value.items();
        for (std::size_t i = 0; i < *n; ++i) {
            if (auto r = run_c_in_into(&c_in_logos_invalid_params_path_segment_t, &s.path[i], segs[i], f.depth + 2); !r)
                return unexpected(std::move(r).error());
        }
    }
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
