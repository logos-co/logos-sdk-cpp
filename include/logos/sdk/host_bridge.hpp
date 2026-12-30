// logos/sdk/host_bridge.hpp: the part of a host app's bridge that is the same for every app.
//
// An app that contains the Runtime calls other modules through a small module of its own, its bridge. `logos-cpp-gen
// bridge` writes one class for it from the app's `.bridge` file (logos-sdk-common's docs/LCN-COMMON.md): the typed
// clients by their aliases, over this `HostBridge`. The rules that permit its calls are made from the same file.
//
// - `HostBridge`: what the app holds. It is made before the Runtime starts and destroyed after the Runtime's shutdown.
// - `BindingState`, `BridgeCallbacks::on_state`: what the app is told of each of its bindings.
// - `detail::BridgeShared`: what the app's object and the module share: the threads, the states, the counts.
// - `detail::BridgeModule`: the module that the Runtime starts, and may stop and start again meanwhile.
//
// Each binding has one route lease (`RouteLease`), which renews, opens again, carries the subscriptions and retries.
// The bridge adds a thread for each, which asks the lease about once a second, and tells the app what it finds.
// [IMPL] all of it.
#ifndef LOGOS_SDK_HOST_BRIDGE_HPP
#define LOGOS_SDK_HOST_BRIDGE_HPP

#include "config.hpp"
#include "consumer.hpp"
#include "expected.hpp"
#include "failure.hpp"
#include "guard.hpp"
#include "provider.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace logos {
namespace host LOGOS_SDK_HIDDEN {

enum class State : std::uint8_t {
    // The binding has a route and a handle, and its last renewal succeeded.
    Ready,
    // A renewal or a new route failed. It kills nothing: calls may fail and events may stop while it lasts, and the
    // next `Ready` says what was lost.
    Failing,
};

struct BindingState {
    State state = State::Failing;
    // Goes up whenever everything that the app holds of this binding is dead: its clients and its subscriptions. The
    // first `Ready` has 1. On a new count the app asks for the client again, reads the state that it shows again, and
    // subscribes again; it subscribes nowhere else, or it might do so twice. 0 before the first `Ready`.
    std::uint64_t count = 0;
    // With `Ready`: events may have been lost since the last one. The clients and the subscriptions go on, and the app
    // reads the state that it shows again.
    bool events_may_be_missing = false;
    // With `Failing`: why.
    std::optional<::logos::sdk::Failure> failure;
};

struct BridgeCallbacks {
    // A binding's state changed. It runs on that binding's own thread, which does nothing else meanwhile, its renewals
    // included: note the state here, and act on another thread. The bridge holds no lock while it runs.
    std::function<void(std::string_view alias, const BindingState& state)> on_state;
};

struct BridgeOptions {
    // How often each binding's lease is asked. At most half of max(validity / 10, 5 s) [ROUTE-LEASE R6].
    std::chrono::milliseconds period{1000};
    // The leases' clocks (`LeaseOptions`). A test gives its stand-in's.
    ::logos::sdk::WallClock clock{};
    ::logos::sdk::MonotonicClock monotonic{};
};

namespace detail {

// Until a binding has had its first handle, it is asked for sooner than each period: after so long, then twice that.
inline constexpr std::chrono::milliseconds kFirstTryPause{100};
// The longest wait that `wait_ready` takes as a figure. A clock's own largest value would overflow it.
inline constexpr std::chrono::hours kLongestWait{24 * 365};

// One contract that the app uses, as the `.bridge` file has it.
struct BindingSpec {
    std::string alias;
    ::logos::sdk::RouteRequest request;
    // Added to the failure when a route opened and its handle was refused; empty: nothing.
    std::string handle_refused_hint;
};

// One start of the bridge's module: from its init to its stop.
struct Run {
    struct Look {
        ::logos::sdk::RouteLease lease;
        std::thread thread;
        // Under the bridge's lock.
        bool woken = false;          // look now
        bool lost = false;           // events may have been lost since the last `Ready`
        bool was_ready = false;
        bool failing = false;
        bool usable = false;         // it has a handle
        std::uint64_t begun = 0;     // looks begun
        std::uint64_t answered = 0;  // the one that gave `usable` and `failure`
        std::optional<::logos::sdk::Failure> failure;
    };

    // [IMPL] What the leases and the routes point to. An app's thread may be in a call while the module stops, and then
    // the Runtime deletes the module: the SDK asks a module to have no such thread, and an app cannot promise it. So
    // this part of the instance is kept until the app's bridge ends. A late use finds it closed and gets NOT_READY.
    std::shared_ptr<::logos::sdk::detail::InstanceCore> core;
    ::logos::sdk::RouteSet set;
    std::vector<Look> looks;
    bool stopping = false;  // under the bridge's lock
    std::mutex end_mu;
    bool ended = false;  // under `end_mu`
};

// The run whose thread this is, if it is one of a bridge.
inline thread_local const Run* g_own_run = nullptr;

// Shared by the app's object and the module. The lock is never held while a lease, a route or the app is called.
class BridgeShared : public std::enable_shared_from_this<BridgeShared> {
public:
    BridgeShared(std::vector<BindingSpec> specs, BridgeCallbacks callbacks, BridgeOptions options)
        : specs_(std::move(specs)), callbacks_(std::move(callbacks)), options_(std::move(options)),
          counts_(specs_.size(), 0u) {}
    BridgeShared(const BridgeShared&) = delete;
    BridgeShared& operator=(const BridgeShared&) = delete;

    // --- The app's side ---

    ::logos::sdk::Result<void> wait_ready(std::chrono::milliseconds timeout) {
        using namespace ::logos::sdk;
        if (is_non_blocking_thread()) {
            return unexpected(Failure::refused_here(OwnRefusal::Thread,
                                                    "wait_ready blocks, and this thread is marked as one that may not"));
        }
        if (g_own_run != nullptr) {
            return unexpected(Failure(ErrorCode::NotReady, "wait_ready inside on_state would wait for itself"));
        }
        const auto until =
            std::chrono::steady_clock::now() + std::min<std::chrono::milliseconds>(timeout, kLongestWait);
        std::unique_lock<std::mutex> lock(mu_);
        std::shared_ptr<Run> asked;  // the run whose bindings were woken for this wait
        std::vector<std::uint64_t> before;  // and the looks that they had begun by then
        for (bool over = false;;) {
            if (closed_) return unexpected(closed_failure());
            if (run_ && run_ != asked) {
                asked = run_;
                before.clear();
                for (auto& l : run_->looks) {
                    before.push_back(l.begun);
                    l.woken = l.woken || !l.usable;
                }
                cv_.notify_all();
            }
            std::optional<std::size_t> missing;
            for (std::size_t i = 0; run_ && i < specs_.size(); ++i) {
                const Run::Look& l = run_->looks[i];
                if (l.usable) continue;
                // One that is older than this wait may be from before the rules were changed.
                if (l.failure.has_value() && l.failure->code == ErrorCode::NotAuthorised && l.answered > before[i]) {
                    return unexpected(told(i, l));
                }
                if (!missing.has_value() || (!run_->looks[*missing].failure.has_value() && l.failure.has_value())) {
                    missing = i;
                }
            }
            if (run_ && !missing.has_value()) return {};
            if (over) {
                if (!run_) return unexpected(Failure(ErrorCode::NotReady, "the bridge's module is not running"));
                return unexpected(told(*missing, run_->looks[*missing]));
            }
            over = cv_.wait_until(lock, until) == std::cv_status::timeout;
        }
    }

    void wake() noexcept {
        const std::lock_guard<std::mutex> lock(mu_);
        if (!run_) return;
        for (auto& l : run_->looks) l.woken = true;
        cv_.notify_all();
    }

    // The binding's lease; an empty one, whose every use answers `NOT_READY`, while the module does not run.
    ::logos::sdk::RouteLease lease(std::size_t i) const {
        const std::lock_guard<std::mutex> lock(mu_);
        return run_ ? run_->looks[i].lease : ::logos::sdk::RouteLease();
    }

    template <class Req, class Resp>
    ::logos::sdk::Result<Resp> runtime_control(std::string_view method, const Req& req) const {
        std::shared_ptr<Run> run;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            run = run_;
        }
        if (!run) {
            return ::logos::sdk::unexpected(
                ::logos::sdk::Failure(::logos::sdk::ErrorCode::NotReady, "the bridge's module is not running"));
        }
        return run->set.call_rc_typed<Req, Resp>(method, req);
    }

    // The app's object goes. A module that still runs is left without its threads and routes.
    void end() noexcept {
        std::shared_ptr<Run> run;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            closed_ = true;
            run = run_;
        }
        cv_.notify_all();
        finish(run);
        const std::lock_guard<std::mutex> lock(mu_);
        runs_.clear();
    }
    bool closed() const noexcept {
        const std::lock_guard<std::mutex> lock(mu_);
        return closed_;
    }

    // --- The module's side ---

    // In the module's init: a lease for each binding, and its thread. The routes open behind it.
    ::logos::sdk::Result<std::shared_ptr<Run>> begin(const ::logos::sdk::Services& services) {
        using namespace ::logos::sdk;
        if (services.core_ptr() == nullptr) return unexpected(Failure(ErrorCode::NotReady, "no Runtime binding"));
        auto run = std::make_shared<Run>();
        run->core = services.core_ptr()->shared_from_this();
        run->set = RouteSet::create(services);
        run->looks = std::vector<Run::Look>(specs_.size());
        for (std::size_t i = 0; i < specs_.size(); ++i) {
            LeaseOptions o;
            o.clock = options_.clock;
            o.monotonic = options_.monotonic;
            o.on_replaced = [self = this->weak_from_this(), of = std::weak_ptr<Run>(run),
                             i](const LeaseReplacement& r) {
                const auto shared = self.lock();
                const auto its_run = of.lock();
                if (shared && its_run) shared->replaced(*its_run, i, r);
            };
            auto lease = run->set.lease(specs_[i].request, std::move(o));
            if (!lease) return unexpected(std::move(lease).error());
            run->looks[i].lease = std::move(*lease);
        }
        {
            const std::lock_guard<std::mutex> lock(mu_);
            if (closed_) return unexpected(closed_failure());
            if (run_) return unexpected(Failure(ErrorCode::NotReady, "the bridge's module is running already"));
            runs_.push_back(run);
            run_ = run;
        }
        const bool started = ::logos::sdk::catch_all([&] {
            for (std::size_t i = 0; i < run->looks.size(); ++i) {
                run->looks[i].thread = std::thread([this, r = run.get(), i] { keep(*r, i); });
            }
        });
        if (!started) {
            finish(run);
            return unexpected(Failure(ErrorCode::Module, "no thread for the bridge"));
        }
        return run;
    }

    // At the module's stop, or when the app's object goes first. When it returns no thread of the run is left, and
    // `on_state` runs no more for it. A second one waits for the first.
    void finish(const std::shared_ptr<Run>& run) noexcept {
        if (!run) return;
        LOGOS_SDK_REQUIRE(g_own_run != run.get(),
                          "a bridge was destroyed, or its module stopped, inside its own on_state");
        const std::lock_guard<std::mutex> once(run->end_mu);
        if (run->ended) return;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            run->stopping = true;
            if (run_ == run) run_.reset();
        }
        cv_.notify_all();
        // First: it ends what a thread waits for in a lease.
        run->set.close();
        for (auto& l : run->looks) {
            if (l.thread.joinable()) l.thread.join();
        }
        run->ended = true;
    }

private:
    static ::logos::sdk::Failure closed_failure() {
        return ::logos::sdk::Failure(::logos::sdk::ErrorCode::NotReady, "the app has destroyed its bridge");
    }

    // The answer of a binding without a handle, with its alias. Under the lock.
    ::logos::sdk::Failure told(std::size_t i, const Run::Look& l) const {
        using namespace ::logos::sdk;
        const BindingSpec& spec = specs_[i];
        if (!l.failure.has_value()) return Failure(ErrorCode::NotReady, spec.alias + ": no answer yet");
        Failure f = *l.failure;
        std::string text = spec.alias + ": ";
        if (f.code == ErrorCode::NotAuthorised) text += "refused, or no decision could be obtained";
        if (f.message.has_value() && !f.message->empty()) {
            if (f.code == ErrorCode::NotAuthorised) text += ": ";
            text += *f.message;
        } else if (f.code != ErrorCode::NotAuthorised) {
            text += "no route yet";
        }
        // The Runtime named a route, and no handle came of it.
        if (f.code == ErrorCode::NotAuthorised && !l.was_ready && !spec.handle_refused_hint.empty() &&
            !l.lease.runtime_route_id().empty()) {
            text += "; " + spec.handle_refused_hint;
        }
        f.message = std::move(text);
        return f;
    }

    // The lease has a new handle. It runs on the thread of whichever use found it, perhaps the app's: it only notes.
    void replaced(Run& run, std::size_t i, const ::logos::sdk::LeaseReplacement& r) noexcept {
        // [ROUTE-LEASE R4, R6] Where the old handle still lived, the lease subscribed on the new one first. Where it
        // had ended, what was published in between is lost, on a renewed route as well as on a new one.
        const bool lost = r.reopened || r.old_route.end_reason().has_value();
        const std::lock_guard<std::mutex> lock(mu_);
        Run::Look& l = run.looks[i];
        l.lost = l.lost || lost;
        l.woken = true;
        cv_.notify_all();
    }

    // A binding's thread.
    void keep(Run& run, std::size_t i) noexcept {
        g_own_run = &run;
        const ::logos::sdk::detail::GuardedScope guarded;
        Run::Look& l = run.looks[i];
        auto pause = std::min(options_.period, kFirstTryPause);
        for (;;) {
            if (!::logos::sdk::catch_all([&] { look(run, i); })) {
                ::logos::sdk::detail::note_caught("the bridge's look at a binding", "it looks again");
            }
            std::unique_lock<std::mutex> lock(mu_);
            if (l.was_ready) pause = options_.period;
            cv_.wait_for(lock, pause, [&] { return run.stopping || l.woken; });
            if (run.stopping) return;
            pause = std::min(options_.period, 2 * pause);
        }
    }

    // Asks the lease once, and tells the app when the answer is another one than before.
    void look(Run& run, std::size_t i) {
        using namespace ::logos::sdk;
        Run::Look& l = run.looks[i];
        std::uint64_t number = 0;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            if (run.stopping) return;
            l.woken = false;
            number = ++l.begun;
        }
        auto asked = l.lease.renew_if_due();
        // In the pause after a failed renewal the lease answers success, and the app's own calls renew as well.
        std::optional<Failure> failure = asked ? l.lease.renewal_failure() : std::optional<Failure>(asked.error());
        const bool usable = !failure.has_value() || l.lease.left_ms().has_value();
        BindingState s;
        bool tell = false;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            if (run.stopping) return;  // the failure is the stop's
            l.answered = number;
            l.usable = usable;
            if (failure.has_value()) {
                tell = !l.failing || !l.failure.has_value() || l.failure->code != failure->code;
                l.failing = true;
                s.state = State::Failing;
                s.failure = failure;
            } else {
                const bool first = !l.was_ready;
                const bool lost = std::exchange(l.lost, false) && !first;
                if (first) ++counts_[i];
                tell = first || l.failing || lost;
                l.was_ready = true;
                l.failing = false;
                s.state = State::Ready;
                s.events_may_be_missing = lost;
            }
            s.count = counts_[i];
            l.failure = std::move(failure);
            cv_.notify_all();
        }
        if (!tell || !callbacks_.on_state) return;
        if (!::logos::sdk::catch_all([&] { callbacks_.on_state(specs_[i].alias, s); })) {
            ::logos::sdk::detail::note_caught("on_state", "the bridge goes on");
        }
    }

    const std::vector<BindingSpec> specs_;
    const BridgeCallbacks callbacks_;
    const BridgeOptions options_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::vector<std::uint64_t> counts_;       // of each binding, over every run
    std::shared_ptr<Run> run_;                // while the module runs
    std::vector<std::shared_ptr<Run>> runs_;  // all of them: see `Run::core`
    bool closed_ = false;
};

// The one bridge of its kind in the process: a module's init is given nothing that could name the app's object.
class BridgeSlot {
public:
    ::logos::sdk::Result<void> take(const std::shared_ptr<BridgeShared>& shared) {
        const std::lock_guard<std::mutex> lock(mu_);
        if (const auto other = shared_.lock(); other && !other->closed()) {
            return ::logos::sdk::unexpected(
                ::logos::sdk::Failure(::logos::sdk::ErrorCode::NotReady, "the process has this bridge already"));
        }
        shared_ = shared;
        return {};
    }
    std::shared_ptr<BridgeShared> get() const {
        const std::lock_guard<std::mutex> lock(mu_);
        return shared_.lock();
    }

private:
    mutable std::mutex mu_;
    std::weak_ptr<BridgeShared> shared_;
};

// [IMPL] Never destroyed: a Runtime's thread may ask for it while the process ends.
template <class Bridge>
BridgeSlot& slot_of() {
    static BridgeSlot* const slot = new BridgeSlot;
    return *slot;
}

// The module that the Runtime starts. `Base` is the generated base class of a module with a lifecycle alone.
template <class Base>
class BridgeModule final : public Base {
public:
    static ::logos::sdk::Result<std::unique_ptr<Base>> start(const BridgeSlot& slot, const ::logos::sdk::ModuleInit& init) {
        using namespace ::logos::sdk;
        std::shared_ptr<BridgeShared> shared = slot.get();
        if (!shared) {
            return unexpected(Failure(ErrorCode::NotReady,
                                      "the app has no bridge: create it before the Runtime starts, and keep it "
                                      "until the Runtime's shutdown is over"));
        }
        std::unique_ptr<BridgeModule> m(new BridgeModule(std::move(shared)));
        auto run = m->shared_->begin(init.services);
        if (!run) return unexpected(std::move(run).error());
        m->run_ = std::move(*run);
        return std::unique_ptr<Base>(std::move(m));
    }

    ~BridgeModule() override { shared_->finish(run_); }
    void destroy() noexcept override { shared_->finish(run_); }

private:
    explicit BridgeModule(std::shared_ptr<BridgeShared> shared) noexcept : shared_(std::move(shared)) {}

    const std::shared_ptr<BridgeShared> shared_;
    std::shared_ptr<Run> run_;
};

}  // namespace detail

// What the app holds. The generated class adds the clients. Every function may be called on any thread, also inside
// `on_state`, unless it says otherwise.
class HostBridge {
public:
    HostBridge(const HostBridge&) = delete;
    HostBridge& operator=(const HostBridge&) = delete;

    // Waits until the module has started and every binding has a route and a handle. The failure is the last answer of a
    // binding that has none, and its message begins with the alias. `NOT_AUTHORISED` ends the wait at once: refused, or
    // no decision could be obtained. Any other code is tried again until the timeout, since it may mean "later". It
    // blocks: refused with `NOT_READY` on a thread that may not (`NonBlockingThreadGuard`), and inside `on_state`.
    ::logos::sdk::Result<void> wait_ready(std::chrono::milliseconds timeout) { return shared_->wait_ready(timeout); }

    // The app came to the front, or the network changed: look at every binding now. It never blocks.
    void wake() noexcept { shared_->wake(); }

protected:
    explicit HostBridge(std::shared_ptr<detail::BridgeShared> shared) noexcept : shared_(std::move(shared)) {}
    ~HostBridge() { shared_->end(); }

    const std::shared_ptr<detail::BridgeShared> shared_;
};

}  // namespace host
}  // namespace logos

#endif  // LOGOS_SDK_HOST_BRIDGE_HPP
