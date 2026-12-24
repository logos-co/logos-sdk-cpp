// tests/modules/watch_confined_impl.cpp: the route lease on a confined module thread (`watch_module` rendered
// `--confined --async-api`), for `lcn-conform consumer --lease-confined` (logos-sdk-common docs/ROUTE-LEASE.md R8).
//
// Its probe runs on the module thread, where a blocking Runtime Control call is refused, so the lease renews and
// re-opens there through prepared calls. It implements the lease operations that row uses, each at the time `value`
// (Unix ms, the stage's clock):
// - 40 opens the lease and waits, without blocking, for `route_async`'s handle (value: its expires_at, note: its
//   route id);
// - 41 reads `channel` through a `MeterModuleClient` made from the lease, as a coroutine call (value: the reading,
//   note: the route id after it);
// - 13 answers what op 43's subscription heard (value: the last event's; note: `heard N | subends CODE:N ...`);
// - 43 subscribes to `meter.changed_event` through a client on the lease, which carries it (R6);
// - 44 answers `replaced=N reopens=N attempts=N` (value: the lease's expires_at);
// - 47 asks the lease's plain form once for a handle with `slot` ms left (0: no deadline): code 0 and its route id,
//   or the refusal;
// - 49 closes, without waiting: the lease (route 0) or its route set (route 1); with route 2 nothing, and the
//   module's destroy closes nothing either, so what is left is the kit's;
// - 51 renews on demand and answers when that renewal has ended (value: the expires_at after it, note: the route id);
// - 52 answers what is left on the current handle (value: ms), or NOT_READY.
// Written to compile cleanly with both exceptions ON and `-fno-exceptions`.
#include "watch_module.hpp"
#include "meter_module_client.hpp"
#include <logos/sdk/consumer.hpp>

#include <array>
#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace {

using namespace logos::sdk;
using logos::client::MeterModuleClient;
using logos::module::WatchModuleBase;

std::uint32_t code_of(const Failure& f) noexcept { return static_cast<std::uint32_t>(static_cast<int>(f.code)); }

::watch::Probe_response make_answer(std::uint32_t code, std::uint64_t value, std::string_view note) {
    ::watch::Probe_response resp;
    resp.code = code;
    resp.value = value;
    resp.note.assign(note.data(), note.size() > 512u ? 512u : note.size());  // route ids are ASCII
    return resp;
}

// `co_await RouteAwait{lease, deadline}`: the lease's asynchronous form (R8), whose callback runs on the module
// thread. A callback made at once does not suspend the coroutine.
class RouteAwait {
public:
    RouteAwait(RouteLease lease, std::optional<std::uint64_t> deadline)
        : lease_(std::move(lease)), deadline_(deadline), state_(std::make_shared<State>()) {}

    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> h) {
        auto st = state_;
        st->handle = h;
        lease_.route_async(deadline_, [st](Result<Route> r) {
            bool resume = false;
            {
                std::lock_guard<std::mutex> lock(st->mu);
                st->out.emplace(std::move(r));
                resume = st->suspended;
            }
            if (resume) st->handle.resume();
        });
        std::lock_guard<std::mutex> lock(st->mu);
        if (st->out.has_value()) return false;
        st->suspended = true;
        return true;
    }
    Result<Route> await_resume() {
        std::lock_guard<std::mutex> lock(state_->mu);
        return std::move(*state_->out);
    }

private:
    struct State {
        std::mutex mu;
        std::optional<Result<Route>> out;
        std::coroutine_handle<> handle{};
        bool suspended = false;
    };
    RouteLease lease_;
    std::optional<std::uint64_t> deadline_;
    std::shared_ptr<State> state_;
};

// `co_await RenewAwait{lease}`: `renew_now_async`, called back on the module thread.
class RenewAwait {
public:
    explicit RenewAwait(RouteLease lease) : lease_(std::move(lease)), state_(std::make_shared<State>()) {}

    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> h) {
        auto st = state_;
        lease_.renew_now_async([st, h](Result<void> r) {
            st->out.emplace(std::move(r));
            if (st->suspended) h.resume();
        });
        st->suspended = !st->out.has_value();
        return st->suspended;
    }
    Result<void> await_resume() { return std::move(*state_->out); }

private:
    struct State {  // the module thread's alone
        std::optional<Result<void>> out;
        bool suspended = false;
    };
    RouteLease lease_;
    std::shared_ptr<State> state_;
};

struct LeaseProbe {
    std::atomic<std::uint64_t> heard{0};
    std::atomic<std::uint64_t> last{0};
    std::array<std::atomic<std::uint64_t>, 16> sub_ends{};
    std::atomic<std::uint64_t> now{0};
    std::atomic<std::uint64_t> replaced{0};
    std::atomic<std::uint64_t> reopens{0};
    std::atomic<std::uint64_t> attempts{0};
};

class WatchConfinedModule final : public WatchModuleBase {
public:
    explicit WatchConfinedModule(RouteSet set) : set_(std::move(set)), probe_(std::make_shared<LeaseProbe>()) {}

    void destroy() noexcept override {
        if (leave_open_) {
            // Never closed and never destroyed, as a module's own global would be: `set_`'s destructor would close it.
            [[maybe_unused]] static Kept* kept = nullptr;
            kept = new Kept{std::move(set_), std::move(lease_), std::move(sub_)};
            return;
        }
        if (lease_.has_value()) lease_->close();
        lease_.reset();
        set_.close();
    }

    Task<Result<::watch::Probe_response>> probe(Invocation inv, ::watch::Probe_request req) override {
        (void)inv;
        if (req.value > 0 && req.op != 44u) probe_->now.store(req.value, std::memory_order_seq_cst);
        if (req.op == 40u) co_return co_await open_lease();
        if (req.op == 13u) co_return make_answer(0u, probe_->last.load(std::memory_order_seq_cst), heard_note());
        if (!lease_.has_value()) co_return unexpected(Failure(ErrorCode::InvalidParams, "no lease"));
        const RouteLease lease = *lease_;
        switch (req.op) {
            case 41u: {
                probe_->attempts.store(1, std::memory_order_seq_cst);
                ::meter::Read_request mr;
                mr.channel = req.channel;
                MeterModuleClient client(lease);
                const std::optional<std::uint64_t> deadline =
                    req.slot > 0 ? std::optional<std::uint64_t>(req.slot) : std::nullopt;
                auto resp = co_await client.read_async(mr, deadline);
                if (!resp) co_return make_answer(code_of(resp.error()), 0u, lease.runtime_route_id());
                co_return make_answer(0u, resp->reading.value, lease.runtime_route_id());
            }
            case 43u: {
                auto heard = probe_;
                auto sub = MeterModuleClient(lease).subscribe_changed_event(
                    [heard](const ::meter::Changed_event& ev) {
                        heard->heard.fetch_add(1, std::memory_order_seq_cst);
                        heard->last.store(ev.value, std::memory_order_seq_cst);
                    },
                    [heard](ErrorCode reason) {
                        const auto code = static_cast<std::uint32_t>(static_cast<int>(reason));
                        heard->sub_ends[code < 16u ? code : 15u].fetch_add(1, std::memory_order_seq_cst);
                    });
                if (!sub) co_return make_answer(code_of(sub.error()), 0u, "");
                sub_ = std::move(*sub);
                co_return make_answer(0u, 0u, "");
            }
            case 44u: {
                const std::string note = "replaced=" + std::to_string(probe_->replaced.load()) +
                                         " reopens=" + std::to_string(probe_->reopens.load()) +
                                         " attempts=" + std::to_string(probe_->attempts.load());
                co_return make_answer(0u, lease.expires_at().value_or(0u), note);
            }
            case 47u: {
                const std::optional<std::uint64_t> deadline =
                    req.slot > 0 ? std::optional<std::uint64_t>(req.slot) : std::nullopt;
                auto r = lease.route(deadline);
                if (!r) co_return make_answer(code_of(r.error()), 0u, "");
                co_return make_answer(0u, lease.expires_at().value_or(0u), lease.runtime_route_id());
            }
            case 49u: {
                if (req.route == 0u) lease.close();
                if (req.route == 1u) set_.close();
                if (req.route == 2u) leave_open_ = true;
                co_return make_answer(0u, 0u, "");
            }
            case 51u: {
                auto r = co_await RenewAwait(lease);
                co_return make_answer(r ? 0u : code_of(r.error()), lease.expires_at().value_or(0u),
                                      lease.runtime_route_id());
            }
            case 53u: {  // [ROUTE-LEASE R7] A blocking call, which this thread refuses.
                ::meter::Read_request mr;
                mr.channel = req.channel;
                auto resp = MeterModuleClient(lease).read(mr);
                if (!resp) co_return make_answer(code_of(resp.error()), 0u, lease.runtime_route_id());
                co_return make_answer(0u, resp->reading.value, lease.runtime_route_id());
            }
            case 52u: {
                const auto left = lease.left_ms();
                if (!left) co_return make_answer(static_cast<std::uint32_t>(LOGOS_ERR_NOT_READY), 0u, "");
                co_return make_answer(0u, *left, "");
            }
            default:
                co_return unexpected(Failure(ErrorCode::InvalidParams, "no op " + std::to_string(req.op)));
        }
    }

private:
    struct Kept {  // op 49, route 2
        RouteSet set;
        std::optional<RouteLease> lease;
        Subscription sub;
    };

    std::string heard_note() const {
        std::string s = "heard " + std::to_string(probe_->heard.load(std::memory_order_seq_cst)) + " | subends";
        for (std::size_t i = 0; i < probe_->sub_ends.size(); ++i) {
            const std::uint64_t n = probe_->sub_ends[i].load(std::memory_order_seq_cst);
            if (n > 0) s += " " + std::to_string(i) + ":" + std::to_string(n);
        }
        return s;
    }

    Task<Result<::watch::Probe_response>> open_lease() {
        LeaseOptions options;
        auto probe = probe_;
        options.clock = [probe] { return probe->now.load(std::memory_order_seq_cst); };
        options.on_replaced = [probe](const LeaseReplacement& r) {
            probe->replaced.fetch_add(1, std::memory_order_seq_cst);
            if (r.reopened) probe->reopens.fetch_add(1, std::memory_order_seq_cst);
        };
        auto lease = set_.lease(MeterModuleClient::route_request(), std::move(options));
        if (!lease) co_return make_answer(code_of(lease.error()), 0u, lease.error().message.value_or(""));
        lease_ = *lease;
        auto first = co_await RouteAwait(*lease, std::nullopt);
        if (!first) co_return make_answer(code_of(first.error()), 0u, first.error().message.value_or(""));
        co_return make_answer(0u, lease->expires_at().value_or(0u), lease->runtime_route_id());
    }

    RouteSet set_;
    std::shared_ptr<LeaseProbe> probe_;
    std::optional<RouteLease> lease_;  // the module thread's alone, as the two below
    Subscription sub_;
    bool leave_open_ = false;
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<WatchModuleBase>> create_watch_module(const ::logos::sdk::ModuleInit& init) {
    auto set = ::logos::sdk::RouteSet::create(init.services);
    if (!set) {
        return ::logos::sdk::unexpected(
            ::logos::sdk::Failure(::logos::sdk::ErrorCode::Module, "Runtime Control binding unavailable"));
    }
    return std::unique_ptr<WatchModuleBase>(new WatchConfinedModule(std::move(set)));
}

}  // namespace module
}  // namespace logos
