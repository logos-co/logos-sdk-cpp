// logos/sdk/host_bridge.hpp: the part of a host app's bridge that is the same for every app.
//
// An app that contains the Runtime calls other modules through a small module of its own, its bridge. `logos-cpp-gen
// bridge` writes one class for it from the app's `.bridge` file (logos-sdk-common's docs/LCN-COMMON.md): the typed
// clients by their aliases, over this `HostBridge`. The rules that permit its calls are made from the same file.
//
// - `HostBridge`: what the app holds. It is made before the Runtime starts and destroyed after the Runtime's shutdown.
// - `BindingState`, `BridgeCallbacks::on_state`: what the app is told of each of its bindings.
// - `WindowThread`, `Call`, `Subscription`, `HostBridge::on_worker`: how an app's window uses the bridge and never
//   waits.
// - `detail::BridgeShared`: what the app's object and the module share: the threads, the states, the counts.
// - `detail::BridgeModule`: the module that the Runtime starts, and may stop and start again meanwhile.
//
// Each binding has one route lease (`RouteLease`), which renews, opens again, carries the subscriptions and retries.
// The bridge adds a thread for each, which asks the lease about once a second, and tells the app what it finds.
//
// The bridge's worker is one thread more, for all that may wait. The operations on one route handle run one at a time
// [SPEC INTERFACE l.1946], so a call from the window would wait for a blocking call or a subscribe that another thread
// makes on the same handle. The worker therefore has a lease of its own for each binding that it uses, made at its
// first use there. That one has a thread of its own too: a renewal that moves subscriptions waits for the call that the
// worker has under way, and the window's route must be renewed meanwhile.
// [IMPL] all of it.
#ifndef LOGOS_SDK_HOST_BRIDGE_HPP
#define LOGOS_SDK_HOST_BRIDGE_HPP

#include "config.hpp"
#include "consumer.hpp"
#include "executor.hpp"
#include "expected.hpp"
#include "failure.hpp"
#include "guard.hpp"
#include "provider.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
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

// Marks the app's window thread, or another one that may never wait: `const logos::host::WindowThread mark;` there, for
// as long as it runs. On it a blocking call answers `NOT_READY` at once and says why, and a prepared or coroutine call
// starts no renewal that it would wait for. With a limit longer than the route has left, such a call answers
// `NOT_READY` while the route is renewed: try it again, or ask the client's lease with `route_async`.
//
// Not covered by the mark: a `subscribe_…` of a client and the end of what it gives, and the end of a `PreparedCall`
// that is under way. They may wait, so they belong in `HostBridge::on_worker`; `events()` and `calls()` of the
// generated class are for the window.
using WindowThread = ::logos::sdk::NonBlockingThreadGuard;

namespace detail {

class BridgeShared;

// A subscription or a call that the app may end without waiting.
struct AppPart {
    // No callback of the app's begins any more: the app ended it, or was told its end or its answer. The callbacks hold
    // it too.
    const std::shared_ptr<std::atomic<bool>> over = std::make_shared<std::atomic<bool>>(false);
    // One of the SDK's, whose end may wait. The subscription is used by the bridge's worker alone, and by the bridge's
    // end after that. The call is the app's until the worker gets it to end it.
    ::logos::sdk::Subscription subscription;
    ::logos::sdk::PreparedCall call;
    // The next of those that the worker is to end; under the bridge's lock.
    std::shared_ptr<AppPart> next;
};

}  // namespace detail

// A subscription made by the bridge (the generated class's `events()`). Nothing here waits, on any thread: the bridge's
// worker subscribes, in the order asked, and unsubscribes, before the next job.
//
// - The object is there before anybody was asked. When the subscribe is refused, `on_end` says so with the code, as it
//   does for a subscription that ends later by itself. It is called once at most, and never after the app's own end.
//   Do not subscribe again inside it at once: a refusal may last, and would come back as fast as it is asked for.
// - After `end()` or the destructor, no handler and no `on_end` begins, but for one that another thread runs, or is
//   about to run, at that moment. So a handler uses nothing that the app frees with this object: it hands the event to
//   the window's thread, and holds what it uses there weakly.
// - When the bridge's module stops, no event comes any more, and a subscription that was made ends without `on_end`:
//   `on_state` has a new count after the next start.
//
// One thread at a time uses one object, as with any other. It may outlive the bridge, and then does nothing.
class Subscription {
public:
    Subscription() noexcept = default;
    Subscription(Subscription&&) noexcept = default;
    Subscription& operator=(Subscription&& o) noexcept {
        if (this != &o) {
            end();
            shared_ = std::move(o.shared_);
            sub_ = std::move(o.sub_);
        }
        return *this;
    }
    ~Subscription() { end(); }

    void end() noexcept;

    // False once it has ended: by the app, or by itself with `on_end`.
    explicit operator bool() const noexcept { return sub_ && !sub_->over->load(std::memory_order_acquire); }

private:
    friend class detail::BridgeShared;
    Subscription(std::weak_ptr<detail::BridgeShared> shared, std::shared_ptr<detail::AppPart> sub) noexcept
        : shared_(std::move(shared)), sub_(std::move(sub)) {}

    std::weak_ptr<detail::BridgeShared> shared_;
    std::shared_ptr<detail::AppPart> sub_;
};

// A call made by the bridge (the generated class's `calls()`). Nothing here waits, on any thread. Keep the object until
// the answer is there: its end gives the call up.
//
// - The handler gets the answer or the failure, on another thread and once at most, perhaps before the object is there.
// - `end()` or the destructor cancels a call that is under way, and then no handler begins, but for one that another
//   thread runs, or is about to run, at that moment. So a handler uses nothing that the app frees with this object: it
//   hands the answer to the window's thread, and holds what it uses there weakly.
// - A call that was given up may have reached the provider all the same.
// - When the bridge's module stops, a call that is under way is cancelled: its handler runs once, with `CANCELLED`,
//   before the module's stop is over, and so before a shutdown answers `LOGOS_OK` [SPEC INTERFACE l.2052]. It is not
//   the one sign of a shutdown: `NOT_READY` or `TRANSPORT_ERROR` can come a moment before. `on_state` has a new count
//   after the next start.
//
// One thread at a time uses one object, as with any other. It may outlive the bridge, and then does nothing.
class Call {
public:
    Call() noexcept = default;
    Call(Call&&) noexcept = default;
    Call& operator=(Call&& o) noexcept {
        if (this != &o) {
            end();
            shared_ = std::move(o.shared_);
            call_ = std::move(o.call_);
        }
        return *this;
    }
    ~Call() { end(); }

    void end() noexcept;

    // Whether the handler may still be called: false once it has begun, and after `end()`.
    explicit operator bool() const noexcept { return call_ && !call_->over->load(std::memory_order_acquire); }

private:
    friend class detail::BridgeShared;
    Call(std::weak_ptr<detail::BridgeShared> shared, std::shared_ptr<detail::AppPart> call) noexcept
        : shared_(std::move(shared)), call_(std::move(call)) {}

    std::weak_ptr<detail::BridgeShared> shared_;
    std::shared_ptr<detail::AppPart> call_;
};

namespace detail {

// Until a binding has had its first handle, it is asked for sooner than each period: after so long, then twice that.
inline constexpr std::chrono::milliseconds kFirstTryPause{100};
// The longest wait that `wait_ready` takes as a figure. A clock's own largest value would overflow it.
inline constexpr std::chrono::hours kLongestWait{24 * 365};
// The jobs that may wait for the worker, the subscribes among them. Ends of subscriptions and calls are not counted:
// they are never refused.
inline constexpr std::size_t kMostJobs = 1024;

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
        std::thread work_thread;  // begun under the lock, with `work`
        // Under the bridge's lock.
        ::logos::sdk::RouteLease work;  // the worker's own, from its first use on
        bool work_woken = false;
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
// The bridge whose worker this thread is, if it is one's.
inline thread_local const BridgeShared* g_own_worker = nullptr;

// Shared by the app's object and the module. The lock is never held while a lease, a route or the app is called. One
// exception: `told` asks a lease for its route's id, which waits for nothing, and no lease calls this class under the
// lock that this takes.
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
        for (auto& l : run_->looks) l.woken = l.work_woken = true;
        cv_.notify_all();
    }

    // The binding's lease, on the worker the worker's own; an empty one, whose every use answers `NOT_READY`, while the
    // module does not run.
    ::logos::sdk::RouteLease lease(std::size_t i) {
        std::shared_ptr<Run> run;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            if (!run_) return {};
            const Run::Look& l = run_->looks[i];
            if (g_own_worker != this) return l.lease;
            if (l.work) return l.work;
            run = run_;
        }
        auto made = make_lease(run, i);
        if (!made) return {};
        const std::lock_guard<std::mutex> lock(mu_);
        Run::Look& l = run->looks[i];
        if (run->stopping || !::logos::sdk::catch_all([&] {
                l.work_thread = std::thread([this, r = run.get(), i] { keep_work(*r, i); });
            })) {
            return {};
        }
        l.work = *made;
        return std::move(*made);
    }

    // Any thread. A job that is refused here, or dropped at the module's stop, ends on the worker as one that has run:
    // what it holds may wait when it ends.
    ::logos::sdk::Result<void> on_worker(::logos::sdk::Closure job) {
        using namespace ::logos::sdk;
        std::list<Closure> one;  // before the lock, so that nothing under it can fail
        if (!job || !::logos::sdk::catch_all([&] { one.push_back(std::move(job)); })) {
            return unexpected(Failure(ErrorCode::Module, "out of memory for a job of the bridge's worker"));
        }
        std::optional<Failure> refused;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            if (refused = refusal(); !refused.has_value() && jobs_.size() >= kMostJobs) {
                refused = Failure(ErrorCode::NotReady, "too many jobs wait for the bridge's worker");
            }
            // Once the worker is over, nobody comes to a list any more: then it ends here, where it waits for nothing.
            if (!worker_over_) {
                std::list<Closure>& to = refused.has_value() ? dropped_ : jobs_;
                to.splice(to.end(), one);
            }
        }
        work_cv_.notify_all();
        if (refused.has_value()) return unexpected(std::move(*refused));
        return {};
    }

    // Any thread. `make(client, handler, on_end)` subscribes, on the worker.
    template <class Client, class OnEvent, class Make>
    ::logos::sdk::Result<Subscription> subscribe(std::size_t i, OnEvent&& on_event, ::logos::sdk::EndCallback on_end,
                                                 Make make) {
        using namespace ::logos::sdk;
        auto s = std::make_shared<AppPart>();
        auto handler = [over = s->over, fn = std::decay_t<OnEvent>(std::forward<OnEvent>(on_event))](auto& ev) mutable {
            if (!over->load(std::memory_order_acquire)) fn(ev);
        };
        EndCallback end([over = s->over, fn = std::move(on_end)](ErrorCode code) {
            if (!over->exchange(true, std::memory_order_acq_rel) && fn) fn(code);
        });
        auto asked = on_worker(
            [this, i, s, make = std::move(make), handler = std::move(handler), end = std::move(end)]() mutable {
                if (s->over->load(std::memory_order_acquire)) return;
                ErrorCode why = ErrorCode::Module;  // also when something was thrown: no memory
                (void)::logos::sdk::catch_all([&] {
                    live_.push_back(s);
                    auto part = make(Client(lease(i)), std::move(handler), end);
                    why = part ? ErrorCode::Ok : part.error().code;
                    if (part) s->subscription = std::move(*part);
                });
                if (why == ErrorCode::Ok) return;
                std::erase(live_, s);
                end(why);
            });
        if (!asked) return unexpected(std::move(asked).error());
        return Subscription(this->weak_from_this(), std::move(s));
    }

    // Any thread, and none waits. `prepare(client, handler)` prepares the call on the window's route, which no blocking
    // call of the worker holds.
    template <class Client, class Resp, class OnAnswer, class Prepare>
    ::logos::sdk::Result<Call> call(std::size_t i, OnAnswer&& on_answer, Prepare prepare) {
        using namespace ::logos::sdk;
        std::shared_ptr<Run> run;  // until this returns: the module may stop meanwhile, and the bridge go
        RouteLease lease;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            // The worker is there before the call is: it ends it.
            if (auto refused = refusal()) return unexpected(std::move(*refused));
            run = run_;
            lease = run->looks[i].lease;
        }
        auto s = std::make_shared<AppPart>();
        auto handler = [over = s->over, fn = std::decay_t<OnAnswer>(std::forward<OnAnswer>(on_answer))](
                           Result<Resp>&& answer) mutable {
            if (!over->exchange(true, std::memory_order_acq_rel)) fn(std::move(answer));
        };
        // Also on a thread that is not marked: the lease may not wait for a renewal here.
        const NonBlockingThreadGuard mark;
        auto prepared = prepare(Client(std::move(lease)), std::move(handler));
        if (!prepared) return unexpected(std::move(prepared).error());
        s->call = std::move(*prepared);
        if (auto sent = s->call.submit(); !sent) {
            s->over->store(true, std::memory_order_release);
            leave(std::move(s));
            return unexpected(std::move(sent).error());
        }
        return Call(this->weak_from_this(), std::move(s));
    }

    // The app's end of a subscription or a call, whose callbacks begin no more: the rest is the worker's.
    void leave(std::shared_ptr<AppPart> s) noexcept {
        {
            const std::lock_guard<std::mutex> lock(mu_);
            if (worker_over_) return;  // the bridge's end has ended it, or it ends here: no Runtime is left to wait for
            s->next = std::move(leaving_);
            leaving_ = std::move(s);
        }
        work_cv_.notify_all();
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

    // The app's object goes. A module that still runs is left without its threads and routes. It waits for the job that
    // runs; the ones that wait are dropped.
    void end() noexcept {
        LOGOS_SDK_REQUIRE(g_own_worker != this, "a bridge was destroyed inside a job of its own worker");
        std::shared_ptr<Run> run;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            closed_ = true;
            run = run_;
        }
        cv_.notify_all();
        work_cv_.notify_all();
        finish(run);
        if (worker_.joinable()) worker_.join();  // none begins any more: `closed_`
        std::shared_ptr<AppPart> leaving;
        std::list<::logos::sdk::Closure> dropped;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            worker_over_ = true;
            leaving = std::move(leaving_);
            dropped.swap(dropped_);
        }
        // What came after the worker's last look, and what the app still holds.
        end_all(std::move(leaving));
        dropped.clear();
        for (auto& s : live_) s->subscription = {};
        live_.clear();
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
            auto lease = make_lease(run, i);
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
    // The worker's jobs that wait are dropped. The one that runs is not waited for, so it may itself wait for the
    // Runtime's shutdown. But a blocking call that it has under way is, as is one of any other thread: a route is
    // released only once the call on it has returned. The Runtime cancels that call at the stop, and has no way to end
    // it when the provider does not react. Every later call answers `NOT_READY`.
    void finish(const std::shared_ptr<Run>& run) noexcept {
        if (!run) return;
        LOGOS_SDK_REQUIRE(g_own_run != run.get(),
                          "a bridge was destroyed, or its module stopped, inside its own on_state");
        const std::lock_guard<std::mutex> once(run->end_mu);
        if (run->ended) return;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            run->stopping = true;
            if (run_ == run) {
                run_.reset();
                dropped_.splice(dropped_.end(), jobs_);
            }
        }
        cv_.notify_all();
        work_cv_.notify_all();
        // First: it ends what a thread waits for in a lease.
        run->set.close();
        for (auto& l : run->looks) {
            if (l.thread.joinable()) l.thread.join();
            if (l.work_thread.joinable()) l.work_thread.join();
        }
        run->ended = true;
    }

private:
    static ::logos::sdk::Failure closed_failure() {
        return ::logos::sdk::Failure(::logos::sdk::ErrorCode::NotReady, "the app has destroyed its bridge");
    }

    // Why the bridge does nothing for the app now, if so. It begins the worker, whatever the answer. Under the lock.
    std::optional<::logos::sdk::Failure> refusal() {
        using namespace ::logos::sdk;
        if (closed_) return closed_failure();
        if (!worker_.joinable() && !::logos::sdk::catch_all([&] { worker_ = std::thread([this] { work(); }); })) {
            return Failure(ErrorCode::Module, "no thread for the bridge's worker");
        }
        if (!run_) return Failure(ErrorCode::NotReady, "the bridge's module is not running");
        return std::nullopt;
    }

    ::logos::sdk::Result<::logos::sdk::RouteLease> make_lease(const std::shared_ptr<Run>& run, std::size_t i) {
        using namespace ::logos::sdk;
        LeaseOptions o;
        o.clock = options_.clock;
        o.monotonic = options_.monotonic;
        o.on_replaced = [self = this->weak_from_this(), of = std::weak_ptr<Run>(run), i](const LeaseReplacement& r) {
            const auto shared = self.lock();
            const auto its_run = of.lock();
            if (shared && its_run) shared->replaced(*its_run, i, r);
        };
        return run->set.lease(specs_[i].request, std::move(o));
    }

    // Ends each of the list, on this thread.
    static void end_all(std::shared_ptr<AppPart> s) noexcept {
        while (s) {
            s->subscription = {};
            s->call = {};
            s = std::exchange(s->next, nullptr);
        }
    }

    // The worker's thread.
    void work() noexcept {
        g_own_worker = this;
        const ::logos::sdk::detail::GuardedScope guarded;
        std::unique_lock<std::mutex> lock(mu_);
        for (;;) {
            work_cv_.wait(lock, [&] { return closed_ || leaving_ || !dropped_.empty() || !jobs_.empty(); });
            if (std::shared_ptr<AppPart> leaving = std::move(leaving_)) {
                lock.unlock();
                for (const AppPart* s = leaving.get(); s != nullptr; s = s->next.get()) {
                    std::erase_if(live_, [&](const auto& l) { return l.get() == s; });
                }
                end_all(std::move(leaving));
                lock.lock();
                continue;
            }
            if (closed_) dropped_.splice(dropped_.end(), jobs_);
            if (!dropped_.empty()) {
                std::list<::logos::sdk::Closure> dropped;
                dropped.swap(dropped_);
                lock.unlock();
                dropped.clear();
                lock.lock();
                continue;
            }
            if (closed_) return;
            std::list<::logos::sdk::Closure> job;
            job.splice(job.end(), jobs_, jobs_.begin());
            lock.unlock();
            if (!::logos::sdk::catch_all([&] { job.front()(); })) {
                ::logos::sdk::detail::note_caught("a job of the bridge's worker", "the bridge goes on");
            }
            job.clear();
            lock.lock();
        }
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

    // The thread of the worker's lease for a binding. The call of the job that meets a failure there tells it, and
    // `replaced` that events may be missing.
    void keep_work(Run& run, std::size_t i) noexcept {
        g_own_run = &run;
        const ::logos::sdk::detail::GuardedScope guarded;
        Run::Look& l = run.looks[i];
        std::unique_lock<std::mutex> lock(mu_);
        while (!run.stopping) {
            l.work_woken = false;
            lock.unlock();
            if (!::logos::sdk::catch_all([&] { (void)l.work.renew_if_due(); })) {
                ::logos::sdk::detail::note_caught("the bridge's look at its worker's route", "it looks again");
            }
            lock.lock();
            cv_.wait_for(lock, options_.period, [&] { return run.stopping || l.work_woken; });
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

    std::condition_variable work_cv_;  // for the worker: something of the next four has changed, or `closed_`
    std::list<::logos::sdk::Closure> jobs_;
    std::list<::logos::sdk::Closure> dropped_;  // refused, or left at a stop: only to be destroyed
    std::shared_ptr<AppPart> leaving_;          // to be ended: a list by `next`, the last asked first
    bool worker_over_ = false;                  // the bridge's end does the rest
    std::thread worker_;                        // from the first job on, begun under the lock and joined by `end`
    std::vector<std::shared_ptr<AppPart>> live_;  // those with a `subscription`: the worker's, then `end`'s
};

}  // namespace detail

inline void Call::end() noexcept {
    if (!call_) return;
    call_->over->store(true, std::memory_order_release);
    // Now, not when the worker comes to it: nobody waits for the answer any more. This waits for nothing.
    call_->call.cancel();
    if (const auto shared = shared_.lock()) shared->leave(std::move(call_));
    call_.reset();
    shared_.reset();
}

inline void Subscription::end() noexcept {
    if (!sub_) return;
    sub_->over->store(true, std::memory_order_release);
    if (const auto shared = shared_.lock()) shared->leave(std::move(sub_));
    sub_.reset();
    shared_.reset();
}

namespace detail {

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
//
// Its destructor waits for the job that the worker runs, so it does not belong on the window's thread. And it does not
// belong after a shutdown that did not answer `LOGOS_OK`: then a call may still be held by a provider in this process
// that nobody can end, and the destructor would wait for it for ever. The app then ends its process without it
// (docs/MODULE-KIT.md 7.2, "The end").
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

    // Runs `job` on the bridge's worker, one job after the other, and returns at once: the place for blocking calls, and
    // for the end of what may wait when it ends. Ask for the client inside the job: the worker's clients have a route
    // of their own, so that no call from the window waits for one of the worker. The first job that uses a binding
    // makes that route, which takes time and can be refused: the call says so. The worker renews nothing, so a long job
    // costs the window no route, but the jobs and the subscriptions after it wait. A call in it that lasts longer than
    // the worker's own route can cost that one: `events_may_be_missing` tells. The worker also ends what the app gave
    // up, a call, a subscription or a refused job. While a job holds it, that is kept, with no bound on how much.
    //
    // `NOT_READY` while the bridge's module does not run and when 1,024 jobs wait. The module's stop drops the jobs
    // that wait. For the one that runs it waits only while that has a blocking call under way; from then on every
    // client answers it with `NOT_READY`. A call that can last belongs in `calls()`, whose end waits for no provider.
    // Whether it ran, was refused or was dropped, a job is destroyed on the worker, so that what it holds makes no
    // other thread wait. Two are not: one that there was no memory for, which ends here, and one that is refused since
    // no thread could be begun for the worker, which ends on a later worker or with the bridge. A job may give another
    // one, and may wait for the Runtime's shutdown. It may not destroy the bridge.
    ::logos::sdk::Result<void> on_worker(::logos::sdk::Closure job) { return shared_->on_worker(std::move(job)); }

protected:
    explicit HostBridge(std::shared_ptr<detail::BridgeShared> shared) noexcept : shared_(std::move(shared)) {}
    ~HostBridge() { shared_->end(); }

    const std::shared_ptr<detail::BridgeShared> shared_;
};

}  // namespace host
}  // namespace logos

#endif  // LOGOS_SDK_HOST_BRIDGE_HPP
