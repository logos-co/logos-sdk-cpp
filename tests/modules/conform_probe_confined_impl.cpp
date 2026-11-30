// tests/modules/conform_probe_confined_impl.cpp: confined + async-api C++ provider for
// `conform_probe_module` (C4 conformance: all 12 `lcn-conform` rows).
#include "conform_probe_module.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#if LOGOS_SDK_EXCEPTIONS
#include <stdexcept>
#endif
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using namespace logos::sdk;
using logos::module::ConformProbeModuleBase;

std::uint64_t current_tid() noexcept {
    return static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}

enum class GateOutcome : std::uint8_t {
    Released,
    RuntimeCancelled,
    TeardownCancelled,
    TimedOut,
};

struct AsyncGateWait {
    std::shared_ptr<CompletionCell<GateOutcome>> cell;
    std::atomic<bool> resolved{false};

    explicit AsyncGateWait(Executor& ex) : cell(std::make_shared<CompletionCell<GateOutcome>>(ex)) {}

    bool resolve(GateOutcome o) noexcept {
        if (resolved.exchange(true, std::memory_order_acq_rel)) return false;
        cell->complete(o);
        return true;
    }
};

class GateTable {
public:
    std::shared_ptr<AsyncGateWait> register_async(std::uint32_t gate, Executor& ex, bool& already_released) {
        std::lock_guard<std::mutex> lock(mu_);
        GateState& g = gates_[gate];
        if (g.released || closed_) {
            already_released = true;
            return nullptr;
        }
        already_released = false;
        auto w = std::make_shared<AsyncGateWait>(ex);
        g.async_waiters.push_back(w);
        return w;
    }

    // Blocking wait used by lane workers (`lane_job`), with a bounded timeout so validation vectors
    // that send `gate=1` without a corresponding `release_gate` finish promptly.
    GateOutcome wait_blocking(std::uint32_t gate, const Invocation& inv, std::chrono::milliseconds bound) {
        auto wake = [this] { cv_.notify_all(); };
        inv.on_cancel(Closure(wake));
        std::unique_lock<std::mutex> lock(mu_);
        const auto deadline = std::chrono::steady_clock::now() + bound;
        while (true) {
            GateState& g = gates_[gate];
            if (g.released) return GateOutcome::Released;
            if (inv.is_teardown_cancelled() || closed_) return GateOutcome::TeardownCancelled;
            if (inv.is_runtime_cancelled()) return GateOutcome::RuntimeCancelled;
            if (cv_.wait_until(lock, deadline) == std::cv_status::timeout) {
                GateState& g2 = gates_[gate];
                if (g2.released) return GateOutcome::Released;
                if (inv.is_teardown_cancelled() || closed_) return GateOutcome::TeardownCancelled;
                if (inv.is_runtime_cancelled()) return GateOutcome::RuntimeCancelled;
                return GateOutcome::TimedOut;
            }
        }
    }

    std::uint32_t release(std::uint32_t gate) {
        std::vector<std::shared_ptr<AsyncGateWait>> waiters;
        {
            std::lock_guard<std::mutex> lock(mu_);
            GateState& g = gates_[gate];
            g.released = true;
            waiters.swap(g.async_waiters);
        }
        cv_.notify_all();
        std::uint32_t count = 0;
        for (auto& w : waiters) {
            if (w && w->resolve(GateOutcome::Released)) ++count;
        }
        return count;
    }

    void release_all_for_teardown() noexcept {
        std::vector<std::shared_ptr<AsyncGateWait>> waiters;
        {
            std::lock_guard<std::mutex> lock(mu_);
            closed_ = true;
            for (auto& kv : gates_) {
                for (auto& w : kv.second.async_waiters) waiters.push_back(std::move(w));
                kv.second.async_waiters.clear();
            }
        }
        cv_.notify_all();
        for (auto& w : waiters) {
            if (w) w->resolve(GateOutcome::TeardownCancelled);
        }
    }

private:
    struct GateState {
        bool released = false;
        std::vector<std::shared_ptr<AsyncGateWait>> async_waiters;
    };

    std::mutex mu_;
    std::condition_variable cv_;
    bool closed_ = false;
    std::unordered_map<std::uint32_t, GateState> gates_;
};

class ConformProbeConfinedModule final : public ConformProbeModuleBase {
public:
    explicit ConformProbeConfinedModule(const ModuleInit& init) : services_(init.services) {
        wait_lane_ = services_.add_lane(LaneConfig{
            .name = "wait",
            .workers = 1,
            .queue_bound = 16,
            .full_policy = FullQueuePolicy::Wait,
            .destroy_policy = DestroyPolicy::Join,
        });
        refuse_lane_ = services_.add_lane(LaneConfig{
            .name = "refuse",
            .workers = 1,
            .queue_bound = 1,
            .full_policy = FullQueuePolicy::Refuse,
            .destroy_policy = DestroyPolicy::Join,
        });
    }

    void destroy() noexcept override { gates_.release_all_for_teardown(); }

    Task<Result<::conform_probe::Capabilities_response>> capabilities(
        Invocation inv, ::conform_probe::Capabilities_request req) override {
        (void)inv;
        (void)req;
        ::conform_probe::Capabilities_response out;
        out.mode = ::conform_probe::Mode::Confined;
        out.async_api = true;
        out.probes = {
            ::conform_probe::Probe_kind::Gate,
            ::conform_probe::Probe_kind::Publish,
            ::conform_probe::Probe_kind::Lane,
            ::conform_probe::Probe_kind::Counts,
#if LOGOS_SDK_EXCEPTIONS
            ::conform_probe::Probe_kind::Panic,
#endif
        };
        co_return out;
    }

    Task<Result<::conform_probe::Counts_response>> counts(Invocation inv,
                                                          ::conform_probe::Counts_request req) override {
        (void)inv;
        (void)req;
        ::conform_probe::Counts_response out;
        out.invocations_outstanding = services_.invocations_outstanding();
        out.last_publish_refusal_code = services_.last_publish_refusal_code();
        out.live_tasks = services_.live_tasks();
        out.posts_refused = services_.posts_refused();
        out.publish_refusals = services_.publish_refusals();
        out.running_lane_jobs = services_.running_lane_jobs();
        co_return out;
    }

    Task<Result<::conform_probe::Hold_gate_response>> hold_gate(Invocation inv,
                                                                ::conform_probe::Hold_gate_request req) override {
        if (inv.is_teardown_cancelled()) co_return unexpected(Failure(ErrorCode::NotReady, "module stopping"));
        if (inv.is_runtime_cancelled()) {
            co_return ::conform_probe::Hold_gate_response{
                .cancelled = true,
                .released = false,
                .thread = current_tid(),
            };
        }
        Executor* ex = services_.core_ptr() ? services_.core_ptr()->resume_executor_ensure_started() : nullptr;
        if (ex == nullptr) co_return unexpected(Failure(ErrorCode::NotReady, "executor closed"));

        bool already_released = false;
        auto wait = gates_.register_async(req.gate, *ex, already_released);
        if (already_released) {
            co_return ::conform_probe::Hold_gate_response{
                .cancelled = false,
                .released = true,
                .thread = current_tid(),
            };
        }
        auto st = inv.state_ptr();
        inv.on_cancel(Closure([wait, st] {
            const GateOutcome o =
                (st && st->is_teardown_cancelled()) ? GateOutcome::TeardownCancelled : GateOutcome::RuntimeCancelled;
            wait->resolve(o);
        }));

        const GateOutcome outcome = co_await *wait->cell;
        if (outcome == GateOutcome::TeardownCancelled || inv.is_teardown_cancelled()) {
            co_return unexpected(Failure(ErrorCode::NotReady, "module stopping"));
        }
        if (outcome == GateOutcome::RuntimeCancelled) {
            co_return ::conform_probe::Hold_gate_response{
                .cancelled = true,
                .released = false,
                .thread = current_tid(),
            };
        }
        co_return ::conform_probe::Hold_gate_response{
            .cancelled = false,
            .released = true,
            .thread = current_tid(),
        };
    }

    Task<Result<::conform_probe::Release_gate_response>> release_gate(
        Invocation inv, ::conform_probe::Release_gate_request req) override {
        (void)inv;
        ::conform_probe::Release_gate_response out;
        out.released_waiters = gates_.release(req.gate);
        co_return out;
    }

    Task<Result<::conform_probe::Publish_burst_response>> publish_burst(
        Invocation inv, ::conform_probe::Publish_burst_request req) override {
        const std::uint32_t sz = req.payload_size > 262144u ? 262144u : req.payload_size;
        std::vector<std::uint8_t> data(sz, static_cast<std::uint8_t>(0xAB));
        ::conform_probe::Publish_burst_response out;
        out.results.reserve(req.count);
        for (std::uint32_t i = 0; i < req.count; ++i) {
            ::conform_probe::Burst_event ev;
            ev.data = data;
            ev.seq = i;
            Result<void> r = req.scoped ? publish_scoped(inv, ev) : publish(services_, ev);
            if (r) {
                ++out.accepted;
                out.results.push_back(0u);
            } else {
                ++out.refused;
                out.results.push_back(static_cast<std::uint32_t>(r.error().code));
            }
        }
        co_return out;
    }

    Task<Result<::conform_probe::Lane_job_response>> lane_job(Invocation inv,
                                                              ::conform_probe::Lane_job_request req) override {
        auto lane = (req.lane == ::conform_probe::Lane_kind::Refuse) ? refuse_lane_ : wait_lane_;
        auto res = co_await run_on_lane<::conform_probe::Lane_job_response>(
            lane, std::move(inv), "lane_job",
            [this, req](const Invocation& view) -> Result<::conform_probe::Lane_job_response> {
                const std::uint64_t tid = current_tid();
                if (req.gate != 0u) {
                    const GateOutcome o = gates_.wait_blocking(req.gate, view, std::chrono::milliseconds(500));
                    if (o == GateOutcome::TeardownCancelled) {
                        return unexpected(Failure(ErrorCode::NotReady, "module stopping"));
                    }
                    if (o == GateOutcome::RuntimeCancelled && req.observe_cancel) {
                        return ::conform_probe::Lane_job_response{
                            .cancelled = true,
                            .completed = false,
                            .refused = false,
                            .thread = tid,
                        };
                    }
                }
                if (req.hold_ms > 0u) {
                    const auto ms = std::chrono::milliseconds(req.hold_ms);
                    if (req.observe_cancel) {
                        if (view.wait_for_cancel(ms)) {
                            if (view.is_teardown_cancelled()) {
                                return unexpected(Failure(ErrorCode::NotReady, "module stopping"));
                            }
                            return ::conform_probe::Lane_job_response{
                                .cancelled = true,
                                .completed = false,
                                .refused = false,
                                .thread = tid,
                            };
                        }
                    } else {
                        std::this_thread::sleep_for(ms);
                    }
                }
                return ::conform_probe::Lane_job_response{
                    .cancelled = false,
                    .completed = true,
                    .refused = false,
                    .thread = tid,
                };
            });
        if (!res && req.lane == ::conform_probe::Lane_kind::Refuse && res.error().code == ErrorCode::NotReady) {
            co_return ::conform_probe::Lane_job_response{
                .cancelled = false,
                .completed = false,
                .refused = true,
                .thread = current_tid(),
            };
        }
        co_return res;
    }

    Task<Result<::conform_probe::Trigger_panic_response>> trigger_panic(
        Invocation inv, ::conform_probe::Trigger_panic_request req) override {
#if LOGOS_SDK_EXCEPTIONS
        switch (req.where) {
            case ::conform_probe::Panic_where::Lane: {
                auto r = co_await run_on_lane<::conform_probe::Trigger_panic_response>(
                    wait_lane_, std::move(inv), "trigger_panic",
                    [](const Invocation&) -> Result<::conform_probe::Trigger_panic_response> {
                        throw std::runtime_error("SECRET lane panic payload must never leak");
                    });
                co_return r;
            }
            case ::conform_probe::Panic_where::End_callback: {
                services_.report_failure_deferred("trigger_panic");
                co_return unexpected(Failure(ErrorCode::Module, panic_text("trigger_panic")));
            }
            case ::conform_probe::Panic_where::Handler:
            case ::conform_probe::Panic_where::Async:
            default:
                throw std::runtime_error("SECRET panic payload must never leak");
        }
#else
        (void)inv;
        (void)req;
        co_return unexpected(Failure(ErrorCode::NotReady, "exceptions disabled"));
#endif
    }

private:
    Services services_;
    GateTable gates_;
    std::shared_ptr<Lane> wait_lane_;
    std::shared_ptr<Lane> refuse_lane_;
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<ConformProbeModuleBase>> create_conform_probe_module(
    const ::logos::sdk::ModuleInit& init) {
    return std::unique_ptr<ConformProbeModuleBase>(new ConformProbeConfinedModule(init));
}

}  // namespace module
}  // namespace logos
