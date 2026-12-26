// tests/test_provider_entry.cpp: the provider entries over a fake host, without generated code.
//
// Every caller the SDK keeps waiting is answered when the instance fails (Q4 (a), G611, G612), the
// borrow of an invocation's context ends with its completion (IF §2.9.2, §2.9.3), and a re-entry on
// the instance's own thread makes progress (IF l.1928, l.2076; G335).
#include "check.hpp"
#include "fake_host.hpp"
#include "owned_frame.hpp"
#include "secret_scan.hpp"

#include <logos/sdk/consumer.hpp>
#include <logos/sdk/gen/logos_common.hpp>
#include <logos/sdk/provider.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#if LOGOS_SDK_EXCEPTIONS
#include <stdexcept>
#endif
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// [G617] The unit suites are not built hidden, and gcc gives the frames of the SDK's coroutine templates
// the program's default visibility, greater than their parameters' (-Wattributes). To the end of the
// file, where they are instantiated.
#pragma GCC visibility push(hidden)

// A map of two texts, as generated code has it: the common document has only nested ones, and for those the
// SDK allocates its own list of what to erase or to drop.
struct Flat {
    std::string first;
    std::string second;
};

namespace logos::sdk::gen {

namespace flat {
inline constexpr std::array<schema::Node, 2> nodes{{
    {.kind = schema::NodeKind::Map, .first = 0, .count = 2, .order = 0},
    {.kind = schema::NodeKind::Primitive, .scalar = schema::Scalar::Tstr},
}};
inline constexpr std::array<schema::Field, 2> fields{{
    {.name = "a", .optional = false, .node = 1},
    {.name = "b", .optional = false, .node = 1},
}};
inline constexpr std::array<std::uint32_t, 2> indices{{0, 1}};
inline constexpr schema::Document document{.name_space = "flat", .nodes = nodes, .fields = fields, .indices = indices};
}  // namespace flat

template <>
struct Codec<Flat> {
    static constexpr bool scalar = false;
    static schema::At at() noexcept { return {&flat::document, 0}; }
    static void read(DecWork& w, const cbor::Value& v, Flat& x) {
        read_member<Tstr>(w, *field(v, "a"), x.first);
        read_member<Tstr>(w, *field(v, "b"), x.second);
    }
    static void write(EncWork& w, const Flat& x) {
        w.w.map(2);
        write_field<Tstr>(w, "a", x.first);
        write_field<Tstr>(w, "b", x.second);
    }
};

}  // namespace logos::sdk::gen

namespace {

// A schema response to materialize with: the SDK refuses an empty one.
const std::uint8_t kAnySchema[1] = {0xa0};

using namespace logos::sdk;
using namespace std::chrono_literals;

using namespace fake_host;

// --- the instance under test ---------------------------------------------------------------------

struct Base {
    virtual ~Base() = default;
    virtual void destroy() {}
};

using Ctx = provider::ProviderContext<Base>;

struct Instance {
    Host host;
    logos_module_context_t* raw = nullptr;

    explicit Instance(bool confined, bool publishes = false) {
        logos_module_init_input_t in = make_input(host, publishes);
        const logos_result_t r = provider::init_unconfigured_impl<Base>(
            &in, &raw, /*declares_events=*/false, confined,
            [](const ModuleInit&) -> Result<std::unique_ptr<Base>> { return std::make_unique<Base>(); });
        CHECK(r.code == LOGOS_OK);
    }
    ~Instance() { destroy(); }
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;

    void destroy() {
        if (raw != nullptr) provider::shared_destroy<Base>(std::exchange(raw, nullptr));
    }
    Ctx& ctx() { return *reinterpret_cast<Ctx*>(raw); }
};

// A flag other threads wait for, with a deadline, so a call that hangs fails its check.
struct Gate {
    std::mutex mu;
    std::condition_variable cv;
    bool open = false;
    void set() {
        std::lock_guard<std::mutex> lock(mu);
        open = true;
        cv.notify_all();
    }
    bool wait(std::chrono::milliseconds limit = 5000ms) {
        std::unique_lock<std::mutex> lock(mu);
        return cv.wait_for(lock, limit, [&] { return open; });
    }
};

// A call made on a thread of its own. `join` gives up after the deadline: the thread is left behind
// with what it uses, and the caller must not destroy the instance.
struct Call {
    std::shared_ptr<Gate> done = std::make_shared<Gate>();
    std::shared_ptr<logos_result_t> result = std::make_shared<logos_result_t>();
    std::shared_ptr<std::string> message = std::make_shared<std::string>();
    std::thread thread;

    explicit Call(std::function<logos_result_t()> fn)
        : thread([fn = std::move(fn), d = done, r = result, m = message] {
              *r = fn();
              if (r->message != nullptr) *m = r->message;
              d->set();
          }) {}
    bool join() {
        if (!done->wait()) {
            thread.detach();
            return false;
        }
        thread.join();
        return true;
    }
};

// --- an async invocation, as the Runtime holds one -----------------------------------------------

// Its memory stays until the test ends, so a use of the context after `execution_release`, which a
// Runtime may have freed by then, is counted instead of read.
struct FakeInvocation {
    logos_provider_invocation_t raw{};
    logos_invocation_context_t ctx{};
    std::vector<std::uint8_t> params;
    std::atomic<bool> cancelled{false};
    std::atomic<int> completions{0};
    std::atomic<int> releases{0};
    std::atomic<int> late_uses{0};
    std::atomic<int> code{-1};
    std::string message;  // read after `released` opens
    Gate released;
    std::function<void()> in_publish;
    std::function<void()> in_release;
    std::atomic<int> in_context_op{0};
    std::atomic<int> released_during_op{0};
    bool admission_caller = false;

    explicit FakeInvocation(const char* method);

    void use() {
        if (releases.load() > 0) late_uses.fetch_add(1);
    }
};

FakeInvocation& fake(const logos_invocation_context_t* c) { return *static_cast<FakeInvocation*>(c->state); }

const logos_invocation_context_vtable_t kFakeContextVtable = {
    kInvocationContextAbiVersion,
    sizeof(logos_invocation_context_vtable_t),
    [](const logos_invocation_context_t* c, logos_caller_view_t* out) {
        FakeInvocation& f = fake(c);
        f.use();
        static const char kRt[] = "rt";
        if (f.admission_caller) {
            out->kind = LOGOS_CALLER_ADMISSION;
            out->value.admission.target_runtime = logos_utf8_view_t{reinterpret_cast<const std::uint8_t*>(kRt), 2};
            for (std::size_t i = 0; i < 32; ++i)
                out->value.admission.admission_id[i] = static_cast<std::uint8_t>(0xd0 + i);
            return ok_result();
        }
        out->kind = LOGOS_CALLER_SYSTEM_SERVICE;
        out->value.system_service = logos_utf8_view_t{reinterpret_cast<const std::uint8_t*>(kRt), 2};
        return ok_result();
    },
    [](const logos_invocation_context_t* c) {
        fake(c).use();
        return fake(c).cancelled.load();
    },
    [](const logos_invocation_context_t* c, const char*, const std::uint8_t*, std::size_t) {
        fake(c).use();
        fake(c).in_context_op.fetch_add(1);
        if (fake(c).in_publish) fake(c).in_publish();
        fake(c).in_context_op.fetch_sub(1);
        return ok_result();
    },
};

FakeInvocation& fake(logos_provider_invocation_t* raw) { return fake(raw->context); }

using Reason = ::logos::invalid_params_reason;

FakeInvocation::FakeInvocation(const char* method) : params(encode_unchecked(Reason{})) {
    ctx = logos_invocation_context_t{&kFakeContextVtable, this};
    raw.abi_version = kAsyncProviderAbiVersion;
    raw.struct_size = sizeof(raw);
    raw.method = method;
    raw.params_cbor = params.data();
    raw.params_cbor_len = params.size();
    raw.context = &ctx;
    raw.complete = [](logos_provider_invocation_t* inv, logos_result_t r, const std::uint8_t*, std::size_t,
                      logos_response_owner_t owner) {
        FakeInvocation& f = fake(inv);
        f.completions.fetch_add(1);
        f.code.store(static_cast<int>(r.code));
        if (r.message != nullptr) f.message = r.message;
        if (owner.release != nullptr) owner.release(owner.state);
    };
    raw.execution_release = [](logos_provider_invocation_t* inv) {
        FakeInvocation& f = fake(inv);
        if (f.in_context_op.load() > 0) f.released_during_op.fetch_add(1);
        f.releases.fetch_add(1);
        if (f.in_release) std::exchange(f.in_release, nullptr)();
        f.released.set();
    };
}

using Handler = Task<Result<Reason>> (*)(Base&, Invocation, Reason);

void submit(Instance& inst, FakeInvocation& inv, Handler handler) {
    provider::async_submit<Base>(inst.raw, &inv.raw,
                                 [&](Ctx& ctx, const std::shared_ptr<detail::InvocationState>& st,
                                     std::string_view method, std::span<const std::uint8_t> params) {
                                     const schema::At at = gen::Codec<Reason>::at();
                                     provider::async_dispatch_method<Reason, Reason>(ctx, st, method, at, at, false,
                                                                                     false, params, handler);
                                 });
}

// What the test and a handler share; each test that uses it starts with a fresh one.
struct Shared {
    Gate started;
    Gate go;
    std::shared_ptr<Lane> lane;
    std::shared_ptr<CompletionCell<bool>> cell;
    std::optional<Invocation> kept;
    std::atomic<int> closures{0};
};
std::shared_ptr<Shared> g_shared;

// A handler that waits for something that never comes.
Task<Result<Reason>> hold(Base&, Invocation inv, Reason r) {
    auto sh = g_shared;
    sh->cell = std::make_shared<CompletionCell<bool>>(*inv.services().core_ptr()->resume_executor_ensure_started());
    sh->started.set();
    (void)co_await *sh->cell;
    co_return r;
}

// [SPEC INTERFACE l.375] What an exception says does not reach standard error (`tests/test_fatal.cpp`).
TEST(entry_init_sets_the_terminate_handler) {
    const Instance inst(/*confined=*/false);
    CHECK(std::get_terminate() == &detail::on_terminate);
}

// --- F9: the borrow of an invocation ends with it ------------------------------------------------

Task<Result<Reason>> keep_view(Base&, Invocation inv, Reason r) {
    g_shared->kept.emplace(inv.borrow_view());
    co_return r;
}

TEST(entry_context_refused_once_released) {
    g_shared = std::make_shared<Shared>();
    Instance inst(/*confined=*/true);
    FakeInvocation inv("keep_view");
    submit(inst, inv, &keep_view);
    CHECK(inv.released.wait());
    const Invocation& view = *g_shared->kept;
    (void)view.is_cancelled();
    auto who = view.caller();
    CHECK(!who && who.error().code == ErrorCode::NotReady);
    const std::uint8_t empty_map[] = {0xa0};
    auto pub = view.publish_scoped_encoded("e", empty_map);
    CHECK(!pub && pub.error().code == ErrorCode::NotReady);
    CHECK_EQ(inv.late_uses.load(), 0);
    g_shared.reset();
}

// [G336] The context a synchronous entry captured is refused once the entry has returned.
TEST(entry_captured_context_refused_after_the_entry) {
    for (const bool confined : {false, true}) {
        Instance inst(confined);
        FakeInvocation inv("sync");
        inst.host.current.store(&inv.ctx);
        std::optional<Invocation> kept;
        auto r = provider::invoke_sync_handler<int, int>(inst.ctx(), "m", 1, [&](Invocation& i, const int& x) -> Result<int> {
            kept.emplace(i.borrow_view());
            CHECK(i.caller().has_value());
            return x;
        });
        CHECK(r.has_value());
        inst.host.current.store(nullptr);
        inv.releases.store(1);  // the entry has returned: the borrow is over
        auto who = kept->caller();
        CHECK(!who && who.error().code == ErrorCode::NotReady);
        CHECK(!kept->is_cancelled());
        CHECK_EQ(inv.late_uses.load(), 0);
    }
}

// [IMPL] An operation the SDK has begun may not be admitted by the Runtime yet, so the release follows
// it. The completion waits for nothing.
TEST(entry_release_follows_the_operations_in_progress) {
    g_shared = std::make_shared<Shared>();
    Instance inst(/*confined=*/true);
    FakeInvocation inv("hold");
    auto in_op = std::make_shared<Gate>();
    auto op_go = std::make_shared<Gate>();
    inv.in_publish = [&] {
        in_op->set();
        (void)op_go->wait();
    };
    submit(inst, inv, &hold);
    CHECK(g_shared->started.wait());
    std::shared_ptr<detail::InvocationState> st = inst.ctx().core->outstanding.find(&inv.raw);
    CHECK(st != nullptr);
    std::thread publisher([&] {
        const Invocation view(inst.ctx().services, st, false);
        const std::uint8_t empty_map[] = {0xa0};
        (void)view.publish_scoped_encoded("e", empty_map);
    });
    CHECK(in_op->wait());
    CHECK(st->complete_err(Failure(ErrorCode::Cancelled)));  // returns while the operation runs
    CHECK_EQ(inv.completions.load(), 1);
    op_go->set();
    publisher.join();
    CHECK(inv.released.wait());
    CHECK_EQ(inv.released_during_op.load(), 0);
    CHECK_EQ(inv.releases.load(), 1);
    CHECK_EQ(inst.ctx().core->outstanding.count(), 0u);
    g_shared.reset();
}

// [SPEC INTERFACE §2.9.2] The Runtime may reuse the invocation's memory once it is released.
TEST(entry_released_address_can_be_submitted_again) {
    g_shared = std::make_shared<Shared>();
    Instance inst(/*confined=*/true);
    FakeInvocation inv("keep_view");
    inv.in_release = [&] { submit(inst, inv, &hold); };
    submit(inst, inv, &keep_view);
    CHECK(inv.released.wait());
    CHECK(g_shared->started.wait());
    CHECK_EQ(inst.ctx().core->outstanding.count(), 1u);
    CHECK(inst.ctx().core->outstanding.find(&inv.raw) != nullptr);
    inst.destroy();
    CHECK_EQ(inv.completions.load(), 2);
    CHECK_EQ(inv.releases.load(), 2);
    g_shared.reset();
}

// --- the end of a thread that work was posted to -------------------------------------------------

// A module started again in the same process mostly gets a module thread with the id of its first life's, which has
// ended. What that life left in a global is let go of there.
Poster g_kept_poster;
std::thread::id g_kept_id;
int g_same_id = 0;

TEST(entry_second_life_lets_go_of_the_first_ones_poster) {
    for (int life = 0; life < 20; ++life) {
        Host host;
        logos_module_context_t* raw = nullptr;
        logos_module_init_input_t in = make_input(host, false);
        const logos_result_t r = provider::init_unconfigured_impl<Base>(
            &in, &raw, /*declares_events=*/false, /*confined=*/true,
            [](const ModuleInit& init) -> Result<std::unique_ptr<Base>> {
                CHECK(!g_kept_poster.runs_on_this_thread());
                if (g_kept_id == std::this_thread::get_id()) ++g_same_id;
                g_kept_id = std::this_thread::get_id();
                g_kept_poster = init.services.poster();
                CHECK(g_kept_poster.runs_on_this_thread());
                return std::make_unique<Base>();
            });
        CHECK(r.code == LOGOS_OK);
        provider::shared_destroy<Base>(raw);
    }
    g_kept_poster = Poster();
    if (g_same_id == 0) std::printf("     race: no later life got the id of the one before\n");
}

// --- F1: every waiter is answered when the instance fails ----------------------------------------

#if LOGOS_SDK_EXCEPTIONS
// A failure made on the module thread itself, once `go` is open, with whatever was posted behind it.
void post_failure(Ctx& ctx, std::shared_ptr<Gate> started, std::shared_ptr<Gate> go) {
    CHECK(ctx.services.poster().post([started, go] {
        started->set();
        (void)go->wait();
        throw std::runtime_error("SECRET");
    }));
    CHECK(started->wait());
}

TEST(entry_confined_failure_answers_queued_sync_call) {
    auto inst = std::make_unique<Instance>(/*confined=*/true);
    Ctx& ctx = inst->ctx();
    auto started = std::make_shared<Gate>();
    auto go = std::make_shared<Gate>();
    post_failure(ctx, started, go);

    auto ran = std::make_shared<std::atomic<bool>>(false);
    Call call([&ctx, ran] {
        return provider::guarded_report(ctx, "queued", [&]() -> logos_result_t {
            auto r = provider::invoke_sync_handler<int, int>(ctx, "m", 1, [&](Invocation&, const int& x) -> Result<int> {
                ran->store(true);
                return x;
            });
            return r ? ok_result() : failure_result(std::move(r).error());
        });
    });
    std::this_thread::sleep_for(50ms);  // the call is queued behind the closure that will throw
    go->set();

    const bool answered = call.join();
    CHECK(answered);
    if (!answered) {
        (void)inst.release();  // the call still uses it
        return;
    }
    CHECK(call.result->code == LOGOS_ERR_MODULE);
    CHECK_EQ(*call.message, std::string(kFailedInstanceText));
    CHECK(!ran->load());
    inst->destroy();
    CHECK_EQ(inst->host.reports.load(), 1);
}

// A deferred invocation whose handler is suspended: the resume would never run [G612].
TEST(entry_confined_failure_answers_suspended_async_invocation) {
    g_shared = std::make_shared<Shared>();
    Instance inst(/*confined=*/true);
    FakeInvocation inv("hold");
    submit(inst, inv, &hold);
    CHECK(g_shared->started.wait());
    auto started = std::make_shared<Gate>();
    auto go = std::make_shared<Gate>();
    post_failure(inst.ctx(), started, go);
    go->set();
    CHECK(inv.released.wait());
    CHECK_EQ(inv.code.load(), static_cast<int>(LOGOS_ERR_MODULE));
    CHECK_EQ(inv.message, std::string(kFailedInstanceText));
    inst.destroy();
    CHECK_EQ(inv.completions.load(), 1);
    CHECK_EQ(inv.releases.load(), 1);
    CHECK_EQ(inst.host.reports.load(), 1);
    g_shared.reset();
}

// The same handler reached through the synchronous entries.
TEST(entry_confined_failure_answers_suspended_sync_bridge) {
    g_shared = std::make_shared<Shared>();
    auto inst = std::make_unique<Instance>(/*confined=*/true);
    Ctx& ctx = inst->ctx();
    Call call([&ctx] {
        auto r = provider::sync_call_async_handler<Reason, Reason>(ctx, "hold", Reason{}, &hold);
        return r ? ok_result() : failure_result(std::move(r).error());
    });
    CHECK(g_shared->started.wait());
    auto started = std::make_shared<Gate>();
    auto go = std::make_shared<Gate>();
    post_failure(ctx, started, go);
    go->set();
    const bool answered = call.join();
    CHECK(answered);
    if (!answered) {
        (void)inst.release();
        return;
    }
    CHECK(call.result->code == LOGOS_ERR_MODULE);
    CHECK_EQ(*call.message, std::string(kFailedInstanceText));
    inst->destroy();
    g_shared.reset();
}

Task<Result<Reason>> lane_throws(Base&, Invocation inv, Reason) {
    co_return co_await run_on_lane<Reason>(g_shared->lane, std::move(inv), "lane_throws",
                                           [](Invocation&) -> Result<Reason> { throw std::runtime_error("SECRET"); });
}

// A lane job that throws fails its own call, named, though its cell can no longer resume it.
TEST(entry_confined_lane_panic_answers_its_own_call) {
    g_shared = std::make_shared<Shared>();
    auto inst = std::make_unique<Instance>(/*confined=*/true);
    g_shared->lane = inst->ctx().services.add_lane(LaneConfig{});
    CHECK(g_shared->lane != nullptr);

    Ctx& ctx = inst->ctx();
    Call call([&ctx] {
        auto r = provider::sync_call_async_handler<Reason, Reason>(ctx, "lane_throws", Reason{}, &lane_throws);
        return r ? ok_result() : failure_result(std::move(r).error());
    });
    const bool answered = call.join();
    CHECK(answered);
    if (!answered) {
        (void)inst.release();
        return;
    }
    CHECK(call.result->code == LOGOS_ERR_MODULE);
    CHECK_EQ(*call.message, std::string("panic in `lane_throws`"));
    inst->destroy();
    CHECK_EQ(inst->host.reports.load(), 1);
    g_shared.reset();
}

TEST(entry_confined_lane_panic_answers_its_own_async_invocation) {
    g_shared = std::make_shared<Shared>();
    Instance inst(/*confined=*/true);
    g_shared->lane = inst.ctx().services.add_lane(LaneConfig{});
    FakeInvocation inv("lane_throws");
    submit(inst, inv, &lane_throws);
    CHECK(inv.released.wait());
    CHECK_EQ(inv.code.load(), static_cast<int>(LOGOS_ERR_MODULE));
    CHECK_EQ(inv.message, std::string("panic in `lane_throws`"));
    inst.destroy();
    CHECK_EQ(inv.completions.load(), 1);
    g_shared.reset();
}

// A lane job that runs until it is cancelled must still see the end of its call, or destroy, which
// joins it, would wait for it.
Task<Result<Reason>> lane_polls(Base&, Invocation inv, Reason r) {
    co_return co_await run_on_lane<Reason>(g_shared->lane, std::move(inv), "lane_polls",
                                           [r](Invocation& view) -> Result<Reason> {
                                               g_shared->started.set();
                                               while (!view.is_cancelled()) std::this_thread::sleep_for(1ms);
                                               return r;
                                           });
}

TEST(entry_confined_failure_cancels_the_running_lane_job) {
    g_shared = std::make_shared<Shared>();
    auto inst = std::make_unique<Instance>(/*confined=*/true);
    g_shared->lane = inst->ctx().services.add_lane(LaneConfig{});
    FakeInvocation inv("lane_polls");
    submit(*inst, inv, &lane_polls);
    CHECK(g_shared->started.wait());
    auto started = std::make_shared<Gate>();
    auto go = std::make_shared<Gate>();
    post_failure(inst->ctx(), started, go);
    go->set();
    CHECK(inv.released.wait());
    Call destroy([&inst] {
        inst->destroy();
        return ok_result();
    });
    const bool joined = destroy.join();
    CHECK(joined);
    if (!joined) {
        (void)inst.release();
        return;
    }
    CHECK_EQ(inv.late_uses.load(), 0);
    CHECK_EQ(inv.completions.load(), 1);
    g_shared.reset();
}
#endif

// --- What a failed instance still runs (plan §3.4 l.797; G612) -------------------------------------

Task<Result<Reason>> notes_start(Base&, Invocation, Reason r) {
    g_shared->started.set();
    co_return r;
}

Task<void> task_notes_start() {
    g_shared->started.set();
    co_return;
}

// A shared instance's handlers and tasks whose start is posted when it fails do not begin, and the calls
// are answered.
TEST(entry_shared_failed_instance_starts_no_handler) {
    g_shared = std::make_shared<Shared>();
    Instance inst(/*confined=*/false);
    Ctx& ctx = inst.ctx();
    auto held = std::make_shared<Gate>();
    auto go = std::make_shared<Gate>();
    CHECK(ctx.core->resume_executor_ensure_started()->post(Closure([held, go] {
        held->set();
        (void)go->wait();
    })));
    CHECK(held->wait());
    FakeInvocation inv("notes_start");
    submit(inst, inv, &notes_start);
    Call sync([&] {
        auto r = provider::sync_call_async_handler<Reason, Reason>(ctx, "notes_start", Reason{}, &notes_start);
        return r ? ok_result() : failure_result(std::move(r).error());
    });
    CHECK(ctx.services.spawn(task_notes_start()));
    for (int i = 0; i < 2500 && ctx.core->task_tracker.live_tasks() != 3; ++i) std::this_thread::sleep_for(2ms);
    CHECK_EQ(ctx.core->task_tracker.live_tasks(), 3u);
    ctx.core->mark_failed_and_report("test");
    go->set();
    CHECK(inv.released.wait());
    CHECK_EQ(inv.code.load(), static_cast<int>(LOGOS_ERR_MODULE));
    CHECK(sync.join());
    CHECK(sync.result->code == LOGOS_ERR_MODULE);
    for (int i = 0; i < 2500 && ctx.core->task_tracker.live_tasks() != 0; ++i) std::this_thread::sleep_for(2ms);
    CHECK_EQ(ctx.core->task_tracker.live_tasks(), 0u);
    CHECK(!g_shared->started.open);
    inst.destroy();
    g_shared.reset();
}

// --- F7: a re-entry on the thread that resumes the instance's handlers (IF l.1924-1928; G335) -------

// Suspends once, on a completion that another posted closure delivers.
Task<Result<Reason>> yield_once(Base&, Invocation inv, Reason r) {
    Executor* ex = inv.services().core_ptr()->resume_executor_ensure_started();
    auto cell = std::make_shared<CompletionCell<bool>>(*ex);
    ex->post(Closure([cell] { (void)cell->complete(true); }));
    (void)co_await *cell;
    co_return r;
}

// Publishes to a direct subscriber, which enters the module again on this thread.
Task<Result<Reason>> publishes(Base&, Invocation inv, Reason r) {
    static constexpr std::uint8_t kEmptyMap[] = {0xa0};
    CHECK(inv.publish_scoped_encoded("coverage_module.ticked", kEmptyMap).has_value());
    co_return r;
}

void reentry_makes_progress(bool confined) {
    auto inst = std::make_unique<Instance>(confined);
    Ctx& ctx = inst->ctx();
    auto inv = std::make_unique<FakeInvocation>("publishes");
    auto nested = std::make_shared<std::atomic<int>>(-1);
    inv->in_publish = [&ctx, nested] {
        auto r = provider::sync_call_async_handler<Reason, Reason>(ctx, "yield_once", Reason{}, &yield_once);
        nested->store(r ? 0 : static_cast<int>(r.error().code));
    };
    submit(*inst, *inv, &publishes);
    const bool answered = inv->released.wait();
    CHECK(answered);
    if (!answered) {
        (void)inst.release();  // the re-entry still uses them
        (void)inv.release();
        return;
    }
    CHECK_EQ(nested->load(), 0);
    CHECK_EQ(inv->code.load(), 0);
    inst->destroy();
    CHECK_EQ(inv->completions.load(), 1);
}

TEST(entry_confined_reentry_of_an_async_handler_makes_progress) { reentry_makes_progress(/*confined=*/true); }
TEST(entry_shared_reentry_of_an_async_handler_makes_progress) { reentry_makes_progress(/*confined=*/false); }

// What ends a re-entry's wait may come from another thread.
TEST(entry_confined_failure_answers_a_reentry) {
    g_shared = std::make_shared<Shared>();
    auto inst = std::make_unique<Instance>(/*confined=*/true);
    Ctx& ctx = inst->ctx();
    auto inv = std::make_unique<FakeInvocation>("publishes");
    auto nested = std::make_shared<std::atomic<int>>(-1);
    inv->in_publish = [&ctx, nested] {
        auto r = provider::sync_call_async_handler<Reason, Reason>(ctx, "hold", Reason{}, &hold);
        nested->store(r ? 0 : static_cast<int>(r.error().code));
    };
    submit(*inst, *inv, &publishes);
    const bool started = g_shared->started.wait();
    CHECK(started);
    std::this_thread::sleep_for(20ms);  // the module thread waits for work again
    if (started) ctx.core->mark_failed_and_report("elsewhere");
    const bool answered = started && inv->released.wait();
    for (int i = 0; answered && nested->load() == -1 && i < 5000; ++i) std::this_thread::sleep_for(1ms);
    CHECK(nested->load() != -1);
    if (nested->load() == -1) {
        (void)inst.release();
        (void)inv.release();
        return;
    }
    CHECK_EQ(nested->load(), static_cast<int>(ErrorCode::Module));
    inst->destroy();
    CHECK_EQ(inv->completions.load(), 1);
    g_shared.reset();
}

// --- F6: a lane job left running is cut off from the instance (IF l.1956-1958; plan §3.3) ----------

struct LateUse {
    std::shared_ptr<Shared> sh = g_shared;
    Gate finished;
    std::atomic<int> code{-1};
    std::atomic<bool> bindings{true};
};
std::shared_ptr<LateUse> g_late;

Task<Result<Reason>> lane_outlives(Base&, Invocation inv, Reason r) {
    // Opens the gate when the last owner of the job is gone, the worker included.
    struct Token {
        std::shared_ptr<LateUse> late;
        explicit Token(std::shared_ptr<LateUse> l) : late(std::move(l)) {}
        Token(const Token&) = delete;
        Token& operator=(const Token&) = delete;
        ~Token() { late->finished.set(); }
    };
    auto token = std::make_shared<Token>(g_late);
    co_return co_await run_on_lane<Reason>(
        g_shared->lane, std::move(inv), "lane_outlives", [r, t = std::move(token)](Invocation& view) -> Result<Reason> {
            LateUse& late = *t->late;
            const Services& sv = view.services();
            const RouteSet opened = RouteSet::create(sv);
            late.sh->started.set();
            (void)late.sh->go.wait(20s);
            static constexpr std::uint8_t kEmptyMap[] = {0xa0};
            const auto pub = sv.publish_encoded("coverage_module.ticked", kEmptyMap);
            late.code.store(pub ? 0 : static_cast<int>(pub.error().code));
            (void)opened.call_rc_raw("describe", kEmptyMap);
            (void)sv.publish_scoped_encoded("coverage_module.ticked", kEmptyMap);
            (void)view.caller();
            (void)view.is_cancelled();
            sv.report_failure("late");
            late.bindings.store(static_cast<bool>(RouteSet::create(sv)));
            return r;
        });
}

void left_running(bool confined) {
    g_shared = std::make_shared<Shared>();
    g_late = std::make_shared<LateUse>();
    Instance inst(confined, /*publishes=*/true);
    LaneConfig cfg;
    cfg.destroy_policy = DestroyPolicy::Detach;
    g_shared->lane = inst.ctx().services.add_lane(cfg);
    FakeInvocation inv("lane_outlives");
    submit(inst, inv, &lane_outlives);
    CHECK(g_shared->started.wait());
    g_shared->lane.reset();
    inst.destroy();
    CHECK_EQ(inv.completions.load(), 1);
    const int accesses = inst.host.accesses.load();
    g_shared->go.set();
    CHECK(g_late->finished.wait());
    CHECK_EQ(g_late->code.load(), static_cast<int>(ErrorCode::NotReady));
    CHECK(!g_late->bindings.load());
    CHECK_EQ(inst.host.publishes.load(), 0);
    CHECK_EQ(inst.host.calls.load(), 0);
    CHECK_EQ(inst.host.reports.load(), 0);
    CHECK_EQ(inst.host.accesses.load(), accesses);
    CHECK_EQ(inv.late_uses.load(), 0);
    g_late.reset();
    g_shared.reset();
}

TEST(entry_shared_detached_job_is_cut_off) { left_running(/*confined=*/false); }
TEST(entry_confined_detached_job_is_cut_off) { left_running(/*confined=*/true); }

// Opens the gate when the last owner of the job is gone, the worker included.
struct Finishes {
    std::shared_ptr<Gate> gate;
    explicit Finishes(std::shared_ptr<Gate> g) : gate(std::move(g)) {}
    Finishes(const Finishes&) = delete;
    Finishes& operator=(const Finishes&) = delete;
    ~Finishes() { gate->set(); }
};
std::shared_ptr<Gate> g_finished;

Task<Result<Reason>> lane_releases(Base&, Invocation inv, Reason r) {
    auto finishes = std::make_shared<Finishes>(g_finished);
    co_return co_await run_on_lane<Reason>(
        g_shared->lane, std::move(inv), "lane_releases",
        [r, f = std::move(finishes)](Invocation& view) -> Result<Reason> {
            RouteSet set = RouteSet::create(view.services());
            if (auto route = set.materialize("r", std::array<std::uint8_t, 32>{}, kAnySchema)) route->release();
            return r;
        });
}

// [SPEC INTERFACE l.1957-1960] The job may be inside a release that destroy's sweep no longer finds. Destroy waits for
// it: after it returned, nothing of the instance is inside a handle's release.
TEST(entry_destroy_waits_for_the_release_of_a_detached_job) {
    for (const bool confined : {false, true}) {
        g_shared = std::make_shared<Shared>();
        g_finished = std::make_shared<Gate>();
        FakeRoute route;
        std::atomic<bool> released{false};
        std::atomic<bool> early{false};
        FakeInvocation inv("lane_releases");
        route.on_release = [&, sh = g_shared] {
            sh->started.set();
            // Destroy has given the job up (step 3) when it answers the invocation. Then until it is over, which it
            // must not be, or long enough for one that does not wait.
            for (int i = 0; i < 2500 && inv.completions.load() == 0; ++i) std::this_thread::sleep_for(2ms);
            (void)sh->go.wait(300ms);
            released.store(true);
        };
        Instance inst(confined);
        inst.host.route = &route;
        LaneConfig cfg;
        cfg.destroy_policy = DestroyPolicy::Detach;
        g_shared->lane = inst.ctx().services.add_lane(cfg);
        submit(inst, inv, &lane_releases);
        CHECK(g_shared->started.wait());
        g_shared->lane.reset();
        Call destroy([&, sh = g_shared] {
            inst.destroy();
            early.store(!released.load());
            sh->go.set();
            return ok_result();
        });
        if (!destroy.join()) std::abort();  // it uses what is above
        CHECK(!early.load());
        CHECK(g_finished->wait());
        CHECK_EQ(route.released, std::string("route "));
        CHECK_EQ(inv.completions.load(), 1);
        g_finished.reset();
        g_shared.reset();
    }
}

// --- an init that fails keeps nothing of what `create` opened ----------------------------------------

using Detail = ::logos::invalid_params_detail;

// One route with a subscription and a prepared call. The route's and the call's callbacks hold this, so nothing
// lets go of it but their release.
struct Opened {
    RouteSet routes;
    Result<Route> route = unexpected(Failure(ErrorCode::NotReady));
    Result<Subscription> sub = unexpected(Failure(ErrorCode::NotReady));
    Result<PreparedCall> call = unexpected(Failure(ErrorCode::NotReady));

    static std::shared_ptr<Opened> with(const Services& services) {
        const std::uint8_t empty_map[1] = {0xa0};
        auto o = std::make_shared<Opened>();
        o->routes = RouteSet::create(services);
        o->route = o->routes.materialize("r", std::array<std::uint8_t, 32>{}, kAnySchema, [o](ErrorCode) {});
        if (!o->route) return o;
        o->sub = o->route->subscribe_raw("e", [](std::vector<std::uint8_t>) {});
        o->call = o->route->prepare_raw("m", empty_map, std::nullopt, [o](Result<std::vector<std::uint8_t>>) {});
        return o;
    }
};

struct ConfiguredBase {
    std::size_t seen = 0;
    virtual ~ConfiguredBase() = default;
    virtual void destroy() {}
    virtual Result<void> apply_configuration(const Detail& cfg) {
        seen = std::get<0>((*cfg.path)[1].arm).size();
        return {};
    }
};

std::vector<std::uint8_t> configuration_input(const Detail& cfg);
Detail secret_detail();

// `_MODULE_init` of either kind; `create` is given the services only.
template <class CreateFn>
logos_result_t init_with(Host& host, bool configured, bool confined, logos_module_context_t** raw, CreateFn&& create) {
    logos_module_init_input_t in = make_input(host);
    if (!configured) {
        return provider::init_unconfigured_impl<ConfiguredBase>(
            &in, raw, /*declares_events=*/false, confined,
            [&](const ModuleInit& init) -> Result<std::unique_ptr<ConfiguredBase>> { return create(init.services); });
    }
    const std::vector<std::uint8_t> input = configuration_input(secret_detail());
    in.configuration_cbor = input.data();
    in.configuration_cbor_len = input.size();
    return provider::init_configured_impl<ConfiguredBase, Detail>(
        &in, raw, /*declares_events=*/false, confined, ConfigurationRoots{}, gen::Codec<Detail>::at(),
        [&](const ModuleInit& init, const Detail&) -> Result<std::unique_ptr<ConfiguredBase>> {
            return create(init.services);
        });
}

// [SPEC INTERFACE l.1606-1607] The host gets no context to destroy, so `_MODULE_init` itself releases what
// `create` opened, in destroy's order, before it returns.
TEST(entry_failed_init_releases_what_create_opened) {
    enum class Fails { Error, Null, Throws };
    for (const Fails how : {Fails::Error, Fails::Null, Fails::Throws}) {
        if (how == Fails::Throws && !LOGOS_SDK_EXCEPTIONS) continue;
        for (const bool configured : {false, true}) {
            for (const bool confined : {false, true}) {
                Host host;
                FakeRoute route;
                host.route = &route;
                std::weak_ptr<Opened> opened;
                bool all = false;
                logos_module_context_t* raw = nullptr;
                const logos_result_t r = init_with(
                    host, configured, confined, &raw,
                    [&](const Services& services) -> Result<std::unique_ptr<ConfiguredBase>> {
                        auto o = Opened::with(services);
                        opened = o;
                        all = o->route.has_value() && o->sub.has_value() && o->call.has_value();
#if LOGOS_SDK_EXCEPTIONS
                        if (how == Fails::Throws) throw std::runtime_error("create");
#endif
                        if (how == Fails::Null) return std::unique_ptr<ConfiguredBase>();
                        return unexpected(Failure(ErrorCode::NotReady, "not now"));
                    });
                const std::string released = route.released;  // before anything else can release it
                CHECK(all);
                CHECK(r.code == (how == Fails::Error ? LOGOS_ERR_NOT_READY : LOGOS_ERR_MODULE));
                CHECK(raw == nullptr);
                CHECK_EQ(released, std::string("call subscription route "));
                CHECK(opened.expired());
            }
        }
    }
}

// Each allocation that gives null in turn: one of `create`'s own, or the context's.
TEST(entry_init_without_memory_for_its_context_keeps_nothing) {
    for (const bool configured : {false, true}) {
        for (int n = 1; n <= 8; ++n) {
            Host host;
            FakeRoute route;
            host.route = &route;
            std::weak_ptr<Opened> opened;
            logos_module_context_t* raw = nullptr;
            secret_scan::fail_nothrow_new(n);
            const logos_result_t r =
                init_with(host, configured, /*confined=*/false, &raw,
                          [&](const Services& services) -> Result<std::unique_ptr<ConfiguredBase>> {
                              opened = Opened::with(services);
                              return std::make_unique<ConfiguredBase>();
                          });
            secret_scan::fail_nothrow_new(0);
            CHECK((r.code == LOGOS_OK) == (raw != nullptr));
            if (raw != nullptr) provider::shared_destroy<ConfiguredBase>(raw);
            CHECK(opened.expired());
        }
    }
}

#if LOGOS_SDK_EXCEPTIONS
// Each `new` of the host's thread throws in turn, the ones of starting the threads too. `create` runs on the
// module thread, whose own do not.
TEST(entry_confined_init_out_of_memory_keeps_nothing) {
    int not_started = 0;
    bool failed = true;
    int n = 1;
    for (; n < 100 && failed; ++n) {
        Host host;
        FakeRoute route;
        host.route = &route;
        const logos_module_init_input_t in = make_input(host);
        std::weak_ptr<Opened> opened;
        bool created = false;
        logos_module_context_t* raw = nullptr;
        secret_scan::fail_new(n);
        const logos_result_t r = provider::init_unconfigured_impl<ConfiguredBase>(
            &in, &raw, /*declares_events=*/false, /*confined=*/true,
            [&](const ModuleInit& init) -> Result<std::unique_ptr<ConfiguredBase>> {
                opened = Opened::with(init.services);
                created = true;
                return std::make_unique<ConfiguredBase>();
            });
        failed = secret_scan::fail_new(0) == 0;
        CHECK((r.code == LOGOS_OK) == (raw != nullptr));
        if (r.message != nullptr && std::string_view(r.message) == "failed to start confined module threads")
            ++not_started;
        if (raw == nullptr) CHECK_EQ(route.released, std::string(created ? "call subscription route " : ""));
        if (raw != nullptr) provider::shared_destroy<ConfiguredBase>(raw);
        CHECK(opened.expired());
    }
    CHECK(!failed);
    CHECK(not_started > 0);
}
#endif

// --- F2: a marked method's payload is erased wherever the SDK held it (INTERFACE §1.4.1) ----------

// A payload whose strings are the secret, one in the string's own buffer and one on the heap.
Detail secret_detail() {
    Detail d;
    auto& path = d.path.emplace();
    path.resize(2);
    path[0].arm.emplace<0>(secret_scan::kSecret);
    path[1].arm.emplace<0>(secret_scan::long_secret());
    return d;
}

const schema::At kDetailAt = gen::Codec<Detail>::at();

TEST(entry_marked_request_is_erased_after_dispatch) {
    Detail d = secret_detail();
    const std::vector<std::uint8_t> params = encode_unchecked(d);
    for (const bool confined : {false, true}) {
        Instance inst(confined);
        Ctx& ctx = inst.ctx();
        std::size_t seen = 0;
        secret_scan::start();
        auto r = provider::dispatch_method<Detail, Reason>(
            ctx, "m", kDetailAt, gen::Codec<Reason>::at(), true, false, params,
            [&](Invocation&, const Detail& req) -> Result<Reason> {
                seen = std::get<0>((*req.path)[1].arm).size();
                return Reason{};
            });
        CHECK_EQ(secret_scan::stop(), 0);
        CHECK(r.has_value());
        CHECK_EQ(seen, secret_scan::long_secret().size());
    }
}

// What a typed entry has converted when a later part is refused (`tests/c2/marked_input.cpp` has the
// rendered converters).
template <class T>
void refused_input_is_erased(provider::CInStep step, const T& in) {
    secret_scan::start();
    { CHECK(!provider::run_c_in(step, &in, 0)); }
    CHECK_EQ(secret_scan::stop(), 0);
}

TEST(entry_partly_converted_common_types_are_erased) {
    const std::string secret = secret_scan::long_secret();

    logos_schema_commitment_t commitment{};
    commitment.commitment_model = secret.c_str();
    commitment.hash_profile = secret.c_str();
    refused_input_is_erased(&provider::c_in_logos_schema_commitment_t, commitment);

    logos_invalid_params_path_segment_t path[2] = {};
    path[0].kind = LOGOS_INVALID_PARAMS_PATH_SEGMENT_ARM_0;
    path[0].value.arm_0 = secret.c_str();
    path[1].kind = 99;
    logos_invalid_params_detail_t detail{};
    detail.reason.kind = LOGOS_INVALID_PARAMS_REASON_ARM_0;
    detail.has_path = true;
    detail.path = path;
    detail.path_count = 2;
    refused_input_is_erased(&provider::c_in_logos_invalid_params_detail_t, detail);
}

#if LOGOS_SDK_EXCEPTIONS
TEST(entry_partly_converted_input_is_erased_when_a_step_throws) {
    const std::string secret = secret_scan::long_secret();
    const provider::CInStep step = [](provider::CInFrame& f, provider::CInFrame&) -> Result<bool> {
        *f.dst = cbor::Value::text(static_cast<const char*>(f.src));
        throw std::bad_alloc();
    };
    secret_scan::start();
    CHECK(!catch_all([&] { (void)provider::run_c_in(step, secret.c_str(), 0); }));
    CHECK_EQ(secret_scan::stop(), 0);
}

// What `body` left in memory when each `new` of it threw in turn. One that the erasing itself makes is
// caught there, and what it did not reach then stays: not counted.
template <class F>
int left_when_each_new_fails(F&& body) {
    int left = 0;
    for (int n = 1; n < 200; ++n) {
        secret_scan::start();
        secret_scan::fail_new(n);
        const bool done = catch_all(body);
        const bool failed = secret_scan::fail_new(0) == 0;
        const int found = secret_scan::stop();
        if (!done || !failed) left += found;
        if (!failed) return n > 2 && done ? left : -1;
    }
    return -1;
}

Flat secret_flat() { return Flat{.first = secret_scan::long_secret(), .second = secret_scan::long_secret()}; }
const schema::At kFlatAt = gen::Codec<Flat>::at();

TEST(entry_codec_out_of_memory_leaves_nothing_marked) {
    const Flat x = secret_flat();
    const std::vector<std::uint8_t> bytes = encode_unchecked(x);
    CHECK_EQ(left_when_each_new_fails([&] {
                 auto d = decode<Flat>(bytes, true);
                 if (d) wipe_typed(*d);
             }),
             0);
    CHECK_EQ(left_when_each_new_fails([&] {
                 auto e = encode(x, true);
                 if (e) wipe(*e);
             }),
             0);
}

TEST(entry_dispatch_out_of_memory_leaves_nothing_marked) {
    const std::vector<std::uint8_t> request = encode_unchecked(secret_flat());
    const std::vector<std::uint8_t> reason = encode_unchecked(Reason{});
    Flat response = secret_flat();
    Instance inst(/*confined=*/false);
    Ctx& ctx = inst.ctx();
    CHECK_EQ(left_when_each_new_fails([&] {
                 (void)provider::dispatch_method<Flat, Reason>(
                     ctx, "m", kFlatAt, gen::Codec<Reason>::at(), true, false, request,
                     [](Invocation&, const Flat&) -> Result<Reason> { return Reason{}; });
             }),
             0);
    CHECK_EQ(left_when_each_new_fails([&] {
                 const int due = secret_scan::fail_new(0);
                 Flat mine = response;
                 const WipeAtEnd wipe_mine(mine, true);
                 secret_scan::fail_new(due);
                 auto r = provider::dispatch_method<Reason, Flat>(
                     ctx, "m", gen::Codec<Reason>::at(), kFlatAt, false, true, reason,
                     [&](Invocation&, const Reason&) -> Result<Flat> { return std::move(mine); });
                 if (r) wipe(*r);
             }),
             0);
}

TEST(entry_typed_input_out_of_memory_leaves_nothing_marked) {
    const std::string secret = secret_scan::long_secret();
    logos_schema_commitment_t commitment{};
    commitment.commitment_model = secret.c_str();
    commitment.hash_profile = secret.c_str();
    commitment.hash_suite = secret.c_str();
    CHECK_EQ(left_when_each_new_fails([&] {
                 auto v = provider::run_c_in(&provider::c_in_logos_schema_commitment_t, &commitment);
                 if (v) v->wipe_tree();
             }),
             0);
    const Flat x = secret_flat();
    CHECK_EQ(left_when_each_new_fails([&] {
                 auto v = provider::encode_checked_value(x, kFlatAt, true);
                 if (v) v->wipe_tree();
             }),
             0);
}

TEST(entry_configuration_out_of_memory_leaves_nothing) {
    const std::vector<std::uint8_t> input = configuration_input(secret_detail());
    // Its value is nested, so only the steps before it is decoded.
    for (int n = 1; n <= 12; ++n) {
        secret_scan::start();
        secret_scan::fail_new(n);
        CHECK(!catch_all([&] {
            (void)provider::check_configuration_input(input, ConfigurationRoots{}, gen::Codec<Detail>::at());
        }));
        CHECK_EQ(secret_scan::fail_new(0), 0);
        CHECK_EQ(secret_scan::stop(), 0);
    }
}
#endif

// The SDK does not know whether what a lane job gives is marked, so it erases what it held of any.
Task<Result<Reason>> reads_on_lane(Base&, Invocation inv, Reason) {
    auto lane = inv.services().add_lane({});
    Result<Detail> r = co_await run_on_lane<Detail>(lane, inv.borrow_view(), "m",
                                                    [](Invocation&) -> Result<Detail> { return secret_detail(); });
    const bool ok = r.has_value();
    wipe_typed(r);  // the handler's own
    Result<std::string> s = co_await run_on_lane<std::string>(
        lane, inv.borrow_view(), "m", [](Invocation&) -> Result<std::string> { return std::string(secret_scan::kSecret); });
    const bool ok2 = s.has_value();
    if (s) wipe(*s);
    if (!ok || !ok2) co_return unexpected(Failure(ErrorCode::Module));
    co_return Reason{};
}

TEST(entry_lane_results_are_erased) {
    const std::vector<std::uint8_t> params = encode_unchecked(Reason{});
    const schema::At at = gen::Codec<Reason>::at();
    for (const bool confined : {false, true}) {
        Instance inst(confined);
        secret_scan::start();
        auto r = provider::dispatch_async_method_sync<Reason, Reason>(inst.ctx(), "m", at, at, false, false, params,
                                                                      &reads_on_lane);
        CHECK(r.has_value());
        inst.destroy();
        CHECK_EQ(secret_scan::stop(), 0);
    }
}

Task<Result<Reason>> fails_while_on_lane(Base&, Invocation inv, Reason) {
    auto lane = inv.services().add_lane({});
    Result<Detail> r = co_await run_on_lane<Detail>(lane, inv.borrow_view(), "m",
                                                    [](Invocation& i) -> Result<Detail> {
                                                        i.services().report_failure_deferred("other");
                                                        return secret_detail();
                                                    });
    if (!r) co_return unexpected(std::move(r).error());
    wipe_typed(r);
    co_return Reason{};
}

TEST(entry_lane_result_of_a_failed_instance_is_erased) {
    const std::vector<std::uint8_t> params = encode_unchecked(Reason{});
    const schema::At at = gen::Codec<Reason>::at();
    for (const bool confined : {false, true}) {
        Instance inst(confined);
        secret_scan::start();
        auto r = provider::dispatch_async_method_sync<Reason, Reason>(inst.ctx(), "m", at, at, false, false, params,
                                                                      &fails_while_on_lane);
        CHECK(!r.has_value());
        inst.destroy();
        CHECK_EQ(secret_scan::stop(), 0);
    }
}

// --- What a call answers when its instance fails while its handler runs (G790) -------------------------

template <class F>
bool until(F&& done) {
    for (int i = 0; i < 2500 && !done(); ++i) std::this_thread::sleep_for(2ms);
    return done();
}

template <class T>
bool answers(const Result<T>& r, std::string_view text) {
    return !r && r.error().code == ErrorCode::Module && r.error().message == text;
}

// Its handler's outcome is replaced whatever it is, and a marked one erased.
TEST(entry_sync_handler_of_an_instance_that_fails_answers_module_error) {
    const std::vector<std::uint8_t> params = encode_unchecked(Reason{});
    for (const bool confined : {false, true}) {
        for (const bool ok : {false, true}) {
            Instance inst(confined);
            secret_scan::start();
            auto r = provider::dispatch_method<Reason, Detail>(
                inst.ctx(), "m", gen::Codec<Reason>::at(), gen::Codec<Detail>::at(), false, true, params,
                [&](Invocation& inv, const Reason&) -> Result<Detail> {
                    inv.services().report_failure_deferred("other");
                    if (!ok) return unexpected(Failure(ErrorCode::NotReady, "not now"));
                    return secret_detail();
                });
            CHECK_EQ(secret_scan::stop(), 0);
            CHECK(answers(r, kFailedInstanceText));
        }
    }
}

Task<Result<Reason>> errs_on_a_failed_instance(Base&, Invocation inv, Reason) {
    inv.services().report_failure_deferred("other");
    co_return unexpected(Failure(ErrorCode::NotReady, "not now"));
}

TEST(entry_async_handler_of_an_instance_that_fails_answers_module_error) {
    for (const bool confined : {false, true}) {
        Instance inst(confined);
        auto r = provider::sync_call_async_handler<Reason, Reason>(inst.ctx(), "m", Reason{}, &errs_on_a_failed_instance);
        CHECK(answers(r, kFailedInstanceText));
        Instance other(confined);
        FakeInvocation inv("m");
        submit(other, inv, &errs_on_a_failed_instance);
        CHECK(inv.released.wait());
        CHECK_EQ(inv.message, std::string(kFailedInstanceText));
    }
}

#if LOGOS_SDK_EXCEPTIONS
// --- Cancel closures (IF l.2105-2111) -------------------------------------------------------------------

// Once cancelled, waits for what its closure does to the instance.
Task<Result<Reason>> cancel_closure_throws(Base&, Invocation inv, Reason r) {
    inv.on_cancel(Closure([] { throw std::runtime_error("SECRET"); }));
    g_shared->started.set();
    (void)co_await inv.cancelled();
    (void)until([&] { return inv.services().core_ptr()->failed.failed(); });
    co_return r;
}

// [G611] What a closure throws is its call's own, and fails the instance.
TEST(entry_cancel_closure_that_throws_fails_its_call) {
    for (const bool confined : {false, true}) {
        g_shared = std::make_shared<Shared>();
        Instance inst(confined);
        FakeInvocation inv("cancelled");
        submit(inst, inv, &cancel_closure_throws);
        CHECK(g_shared->started.wait());
        provider::async_request_cancel<Base>(inst.raw, &inv.raw);
        CHECK(inv.released.wait());
        CHECK_EQ(inv.code.load(), static_cast<int>(LOGOS_ERR_MODULE));
        CHECK_EQ(inv.message, std::string("panic in `cancelled`"));
        CHECK(until([&] { return inst.host.reports.load() == 1; }));
        inst.destroy();
        CHECK_EQ(inv.completions.load(), 1);
        CHECK_EQ(inst.host.reports.load(), 1);
        g_shared.reset();
    }
}

Task<Result<Reason>> registers_a_throwing_closure(Base&, Invocation inv, Reason r) {
    inv.on_cancel(Closure([] { throw std::runtime_error("SECRET"); }));
    co_return r;
}

// The same for one registered when the call is cancelled already, which runs at once.
TEST(entry_cancel_closure_that_throws_at_once_fails_its_call) {
    for (const bool confined : {false, true}) {
        for (const bool async_handler : {false, true}) {
            Instance inst(confined);
            FakeInvocation inv("sync");
            inv.cancelled.store(true);
            inst.host.current.store(&inv.ctx);
            auto r = async_handler
                         ? provider::sync_call_async_handler<Reason, Reason>(inst.ctx(), "sync", Reason{},
                                                                             &registers_a_throwing_closure)
                         : provider::invoke_sync_handler<Reason, Reason>(
                               inst.ctx(), "sync", Reason{}, [](Invocation& i, const Reason& x) -> Result<Reason> {
                                   i.on_cancel(Closure([] { throw std::runtime_error("SECRET"); }));
                                   return x;
                               });
            CHECK(answers(r, "panic in `sync`"));
            CHECK(until([&] { return inst.host.reports.load() == 1; }));
            inst.host.current.store(nullptr);
        }
    }
}

Task<Result<Reason>> holds_with_a_closure(Base&, Invocation inv, Reason r) {
    auto sh = g_shared;
    inv.on_cancel(Closure([sh] {
        sh->closures.fetch_add(1);
        throw std::runtime_error("SECRET");
    }));
    sh->kept.emplace(inv.borrow_view());
    sh->cell = std::make_shared<CompletionCell<bool>>(*inv.services().core_ptr()->resume_executor_ensure_started());
    sh->started.set();
    (void)co_await *sh->cell;
    co_return r;
}

// [G790] A failed confined instance answers the calls that wait, and their closures run once: no other of the
// author's code does. The call reads as cancelled, and what a closure throws changes nothing more.
TEST(entry_cancel_closures_run_on_a_failed_instance) {
    g_shared = std::make_shared<Shared>();
    Instance inst(/*confined=*/true);
    FakeInvocation inv("holds");
    submit(inst, inv, &holds_with_a_closure);
    CHECK(g_shared->started.wait());
    auto started = std::make_shared<Gate>();
    auto go = std::make_shared<Gate>();
    post_failure(inst.ctx(), started, go);
    go->set();
    CHECK(inv.released.wait());
    CHECK_EQ(inv.message, std::string(kFailedInstanceText));
    CHECK(until([&] { return g_shared->closures.load() == 1; }));
    const Invocation& view = *g_shared->kept;
    CHECK(view.is_runtime_cancelled() && !view.is_teardown_cancelled());
    std::thread::id ran;
    view.on_cancel(Closure([&] {
        ran = std::this_thread::get_id();
        throw std::runtime_error("SECRET");
    }));
    CHECK(ran == std::this_thread::get_id());
    inst.destroy();
    CHECK_EQ(g_shared->closures.load(), 1);
    CHECK_EQ(inv.completions.load(), 1);
    CHECK_EQ(inst.host.reports.load(), 1);
    g_shared.reset();
}
#endif

// --- F15: the SDK's copies of a configuration are erased too -----------------------------------------

// A `configuration_input` for an all-zero schema.
std::vector<std::uint8_t> configuration_input(const Detail& cfg) {
    const std::vector<std::uint8_t> zero(32);
    std::vector<std::uint8_t> out;
    cbor::Writer w(out);
    w.map(3);
    w.text("value");
    w.bytes(encode_unchecked(cfg));
    w.text("value_revision");
    w.uint(1);
    w.text("schema_commitment");
    w.map(5);
    w.text("hash_suite");
    w.text(LOGOS_SCHEMA_COMMITMENT_HASH_SUITE_LITERAL);
    w.text("schema_root");
    w.bytes(zero);
    w.text("hash_profile");
    w.text(LOGOS_SCHEMA_COMMITMENT_HASH_PROFILE_LITERAL);
    w.text("commitment_model");
    w.text(LOGOS_SCHEMA_COMMITMENT_COMMITMENT_MODEL_LITERAL);
    w.text("schema_subtree_root");
    w.bytes(zero);
    return out;
}

TEST(entry_configuration_is_erased_after_init_and_apply) {
    const std::vector<std::uint8_t> input = configuration_input(secret_detail());
    for (const bool confined : {false, true}) {
        Host host;
        logos_module_init_input_t in = make_input(host);
        in.configuration_cbor = input.data();
        in.configuration_cbor_len = input.size();
        logos_module_context_t* raw = nullptr;
        std::size_t seen = 0;
        secret_scan::start();
        const logos_result_t r = provider::init_configured_impl<ConfiguredBase, Detail>(
            &in, &raw, /*declares_events=*/false, confined, ConfigurationRoots{}, kDetailAt,
            [&](const ModuleInit&, const Detail& cfg) -> Result<std::unique_ptr<ConfiguredBase>> {
                seen = std::get<0>((*cfg.path)[1].arm).size();
                return std::make_unique<ConfiguredBase>();
            });
        CHECK_EQ(secret_scan::stop(), 0);
        CHECK(r.code == LOGOS_OK);
        CHECK_EQ(seen, secret_scan::long_secret().size());
        if (raw == nullptr) continue;
        secret_scan::start();
        const logos_result_t a = provider::shared_apply_configuration<ConfiguredBase, Detail>(
            raw, input.data(), input.size(), ConfigurationRoots{}, kDetailAt);
        CHECK_EQ(secret_scan::stop(), 0);
        CHECK(a.code == LOGOS_OK);
        auto& ctx = *reinterpret_cast<provider::ProviderContext<ConfiguredBase>*>(raw);
        CHECK_EQ(ctx.instance->seen, secret_scan::long_secret().size());
        provider::shared_destroy<ConfiguredBase>(raw);
    }
}

TEST(entry_marked_response_is_erased_after_dispatch) {
    const std::vector<std::uint8_t> params = encode_unchecked(Reason{});
    for (const bool confined : {false, true}) {
        Instance inst(confined);
        Ctx& ctx = inst.ctx();
        secret_scan::start();
        auto r = provider::dispatch_method<Reason, Detail>(
            ctx, "m", gen::Codec<Reason>::at(), kDetailAt, false, true, params,
            [&](Invocation&, const Reason&) -> Result<Detail> { return secret_detail(); });
        CHECK(r.has_value());
        wipe(*r);  // the entry's own, as `shared_dispatch` does
        CHECK_EQ(secret_scan::stop(), 0);
    }
}

Task<Result<Detail>> echo(Base&, Invocation, Detail d) {
    Result<Detail> r = std::move(d);
    wipe_typed(d);  // the handler's own parameter
    co_return r;
}

TEST(entry_marked_payloads_are_erased_after_an_async_invocation) {
    for (const bool confined : {false, true}) {
        Instance inst(confined);
        FakeInvocation inv("echo");
        Detail d = secret_detail();
        inv.params = encode_unchecked(d);
        inv.raw.params_cbor = inv.params.data();
        inv.raw.params_cbor_len = inv.params.size();
        secret_scan::start();
        provider::async_submit<Base>(inst.raw, &inv.raw,
                                     [&](Ctx& ctx, const std::shared_ptr<detail::InvocationState>& st,
                                         std::string_view method, std::span<const std::uint8_t> params) {
                                         provider::async_dispatch_method<Detail, Detail>(
                                             ctx, st, method, kDetailAt, kDetailAt, true, true, params, &echo);
                                     });
        CHECK(inv.released.wait());
        inst.destroy();  // the frames are gone
        CHECK_EQ(secret_scan::stop(), 0);
        CHECK_EQ(inv.code.load(), static_cast<int>(LOGOS_OK));
    }
}

TEST(entry_marked_payloads_are_erased_after_a_sync_bridge) {
    const std::vector<std::uint8_t> params = encode_unchecked(secret_detail());
    for (const bool confined : {false, true}) {
        Instance inst(confined);
        secret_scan::start();
        auto r = provider::dispatch_async_method_sync<Detail, Detail>(inst.ctx(), "echo", kDetailAt, kDetailAt, true,
                                                                      true, params, &echo);
        CHECK(r.has_value());
        wipe(*r);
        inst.destroy();
        CHECK_EQ(secret_scan::stop(), 0);
    }
}

// --- A frame of an author's own coroutine type, destroyed while it is suspended ----------------------

// On the thread that resumes the instance's coroutines. Records, and leaves the checks to the test's thread.
template <class F>
void on_resume_thread(Instance& inst, F fn) {
    auto done = std::make_shared<Gate>();
    Executor* ex = inst.ctx().core->resume_executor_ensure_started();
    CHECK(ex != nullptr && ex->post(Closure([&fn, done] {
        fn();
        done->set();
    })));
    CHECK(done->wait(60s));
}

// The frame is destroyed there before what it waits for comes, or with its resume posted already. `come` returns once
// that has resumed whoever waits for it.
template <class Await, class Come>
bool destroyed_while_suspended(Instance& inst, bool posted, Await await, Come come) {
    bool suspended = false;
    on_resume_thread(inst, [&] {
        const OwnedFrame frame = await();
        suspended = !frame.h.done();
        if (posted) come();
    });
    if (!posted) come();
    on_resume_thread(inst, [] {});  // what was posted before has run
    return suspended;
}

OwnedFrame awaits_lane(std::shared_ptr<Lane> lane, Invocation inv, std::function<Result<Detail>(Invocation&)> work) {
    auto r = co_await run_on_lane<Detail>(std::move(lane), std::move(inv), "m", std::move(work));
    wipe_typed(r);
}

// Runs once the job before it has ended, on a lane of one worker.
struct NextJob final : LaneJobBase {
    Gate* ran;
    explicit NextJob(Gate& g) noexcept : ran(&g) {}
    std::string_view method() const noexcept override { return "next"; }
    bool is_cancelled() const noexcept override { return false; }
    void run() override { ran->set(); }
    void reject(ErrorCode) noexcept override {}
};

TEST(entry_frame_destroyed_while_its_lane_job_runs) {
    for (const bool confined : {false, true}) {
        for (const bool posted : {false, true}) {
            Instance inst(confined);
            const auto lane = inst.ctx().services.add_lane({});
            Gate begun, go, ended;
            std::atomic<bool> whole{false};
            auto captured = std::make_shared<std::string>("what the job captured");
            const std::weak_ptr<std::string> kept = captured;
            secret_scan::start();
            const bool suspended = destroyed_while_suspended(
                inst, posted,
                [&] {
                    return awaits_lane(lane, Invocation(inst.ctx().services),
                                       [&, mine = std::exchange(captured, nullptr)](Invocation& inv) -> Result<Detail> {
                                           begun.set();
                                           (void)go.wait();
                                           whole.store(*mine == "what the job captured" && !inv.is_cancelled());
                                           return secret_detail();
                                       });
                },
                [&] {
                    (void)begun.wait();
                    go.set();
                    (void)lane->submit(std::make_shared<NextJob>(ended));
                    (void)ended.wait();
                });
            CHECK(suspended);
            CHECK(whole.load());
            CHECK(ended.open);
            inst.destroy();
            CHECK(kept.expired());
            CHECK_EQ(secret_scan::stop(), 0);
        }
    }
}

OwnedFrame awaits_publish(Services services) {
    const Detail event;
    (void)co_await services.publish_async("e", event);
}

// In shared mode the callback is made there and then, and nothing suspends.
TEST(entry_frame_destroyed_while_its_event_is_published) {
    for (const bool confined : {false, true}) {
        for (const bool posted : {false, true}) {
            Instance inst(confined, /*publishes=*/true);
            Gate go;
            inst.host.on_publish = [&] {
                if (confined) (void)go.wait();
            };
            const Services services = inst.ctx().services;
            const bool suspended = destroyed_while_suspended(
                inst, posted, [&] { return awaits_publish(services); },
                [&] {
                    go.set();
                    (void)services.publish("e", Detail{});  // the publisher takes it after the first one's answer
                    (void)until([&] { return inst.host.publishes.load() == 2; });
                });
            CHECK_EQ(suspended, confined);
            CHECK_EQ(inst.host.publishes.load(), 2);
        }
    }
}

OwnedFrame awaits_cancel(Invocation inv) { (void)co_await inv.cancelled(); }

TEST(entry_frame_destroyed_while_it_waits_for_its_cancel) {
    for (const bool confined : {false, true}) {
        for (const bool posted : {false, true}) {
            Instance inst(confined);
            const Invocation inv(inst.ctx().services);
            CHECK(destroyed_while_suspended(
                inst, posted, [&] { return awaits_cancel(inv.borrow_view()); },
                [&] { inv.state_ptr()->signal_cancel(/*is_teardown=*/false); }));
        }
    }
}

// --- RC v5 schema_root verification in _MODULE_init (INTERFACE §2.5, §5.2) -----------------------

TEST(entry_init_verifies_rc_schema_root_before_any_rc_call) {
    std::array<std::uint8_t, 32> expected{};
    for (std::size_t i = 0; i < 32; ++i) expected[i] = static_cast<std::uint8_t>(0x30 + i);

    // Matching schema_root -> OK
    {
        Host host;
        logos_module_init_input_t in = make_input(host, /*publishes=*/false, expected);
        logos_module_context_t* raw = nullptr;
        const logos_result_t r = provider::init_unconfigured_impl<Base>(
            &in, &raw, /*declares_events=*/false, /*confined=*/false,
            [](const ModuleInit&) -> Result<std::unique_ptr<Base>> { return std::make_unique<Base>(); }, expected,
            /*accepts_admission_reference=*/false);
        CHECK(r.code == LOGOS_OK && raw != nullptr);
        provider::shared_destroy<Base>(raw);
    }

    // Flipped byte in rc_vtable.schema_root -> VERSION_MISMATCH, *out_context == nullptr, factory & RC untouched
    {
        Host host;
        auto flipped = expected;
        flipped[17] ^= 0x04;
        logos_module_init_input_t in = make_input(host, /*publishes=*/false, flipped);
        logos_module_context_t* raw = reinterpret_cast<logos_module_context_t*>(0x1);
        bool factory_called = false;
        const logos_result_t r = provider::init_unconfigured_impl<Base>(
            &in, &raw, /*declares_events=*/false, /*confined=*/false,
            [&](const ModuleInit&) -> Result<std::unique_ptr<Base>> {
                factory_called = true;
                return std::make_unique<Base>();
            },
            expected, /*accepts_admission_reference=*/false);
        CHECK(r.code == LOGOS_ERR_VERSION_MISMATCH);
        CHECK(raw == nullptr);
        CHECK(!factory_called);
        CHECK_EQ(host.calls.load(), 0);
        CHECK_EQ(host.reports.load(), 0);
    }
}

// --- IC v2 union logos_caller_view_t & LOGOS_CALLER_ADMISSION gating (INTERFACE §2.6, §2.9.3) ----

struct AdmissionCtxHost {
    std::string target_runtime = "rt-open-target";
    std::array<std::uint8_t, 32> admission_id{};
    bool invalid_utf8 = false;
    logos_invocation_context_t ctx{};

    AdmissionCtxHost() {
        for (std::size_t i = 0; i < 32; ++i) admission_id[i] = static_cast<std::uint8_t>(0xc0 + i);
        ctx = logos_invocation_context_t{&vtable(), this};
    }

    static const logos_invocation_context_vtable_t& vtable() {
        static const logos_invocation_context_vtable_t v = {
            kInvocationContextAbiVersion,
            sizeof(logos_invocation_context_vtable_t),
            [](const logos_invocation_context_t* c, logos_caller_view_t* out) {
                const auto* self = static_cast<const AdmissionCtxHost*>(c->state);
                out->kind = LOGOS_CALLER_ADMISSION;
                if (self->invalid_utf8) {
                    static const std::uint8_t kBad[] = {0xff, 0xfe};
                    out->value.admission.target_runtime = logos_utf8_view_t{kBad, sizeof(kBad)};
                } else {
                    out->value.admission.target_runtime = logos_utf8_view_t{
                        reinterpret_cast<const std::uint8_t*>(self->target_runtime.data()),
                        self->target_runtime.size()};
                }
                std::memcpy(out->value.admission.admission_id, self->admission_id.data(), 32);
                return ok_result();
            },
            [](const logos_invocation_context_t*) { return false; },
            [](const logos_invocation_context_t*, const char*, const std::uint8_t*, std::size_t) {
                return ok_result();
            },
        };
        return v;
    }
};

TEST(entry_admission_caller_rejected_on_non_opting_provider) {
    AdmissionCtxHost adm;
    for (const bool confined : {false, true}) {
        Host host;
        logos_module_init_input_t in = make_input(host, /*publishes=*/false);
        logos_module_context_t* raw = nullptr;
        const logos_result_t ir = provider::init_unconfigured_impl<Base>(
            &in, &raw, /*declares_events=*/false, confined,
            [](const ModuleInit&) -> Result<std::unique_ptr<Base>> { return std::make_unique<Base>(); },
            std::nullopt, /*accepts_admission_reference=*/false);
        CHECK(ir.code == LOGOS_OK && raw != nullptr);
        auto& ctx = *reinterpret_cast<Ctx*>(raw);
        host.current.store(&adm.ctx);

        // 1. Direct Services::caller() rejects LOGOS_CALLER_ADMISSION with MODULE_ERROR.
        auto who = ctx.services.caller();
        CHECK(!who && who.error().code == ErrorCode::Module);

        // 2. Sync dispatch rejects LOGOS_CALLER_ADMISSION before calling the handler.
        bool handler_called = false;
        auto sync_res = provider::invoke_sync_handler<int, int>(
            ctx, "op", 1, [&](Invocation&, const int& x) -> Result<int> {
                handler_called = true;
                return x;
            });
        CHECK(!sync_res && sync_res.error().code == ErrorCode::Module);
        CHECK(!handler_called);

        // 3. Async provider submit rejects LOGOS_CALLER_ADMISSION before invoking route_fn.
        FakeInvocation async_inv("op");
        async_inv.admission_caller = true;
        bool async_called = false;
        provider::async_submit<Base>(
            raw, &async_inv.raw,
            [&](Ctx&, const std::shared_ptr<detail::InvocationState>& st, std::string_view,
                std::span<const std::uint8_t>) {
                async_called = true;
                st->complete_ok({0xa0});
            });
        CHECK(async_inv.released.wait());
        CHECK_EQ(async_inv.code.load(), static_cast<int>(LOGOS_ERR_MODULE));
        CHECK(!async_called);

        host.current.store(nullptr);
        provider::shared_destroy<Base>(raw);
    }
}

TEST(entry_admission_caller_accepted_on_opting_provider) {
    AdmissionCtxHost adm;
    for (const bool confined : {false, true}) {
        Host host;
        logos_module_init_input_t in = make_input(host, /*publishes=*/false);
        logos_module_context_t* raw = nullptr;
        const logos_result_t ir = provider::init_unconfigured_impl<Base>(
            &in, &raw, /*declares_events=*/false, confined,
            [](const ModuleInit&) -> Result<std::unique_ptr<Base>> { return std::make_unique<Base>(); },
            std::nullopt, /*accepts_admission_reference=*/true);
        CHECK(ir.code == LOGOS_OK && raw != nullptr);
        auto& ctx = *reinterpret_cast<Ctx*>(raw);
        host.current.store(&adm.ctx);

        // Sync dispatch succeeds and surfaces exact CallerKind::Admission fields.
        auto sync_res = provider::invoke_sync_handler<int, int>(
            ctx, "op", 7, [&](Invocation& inv, const int& x) -> Result<int> {
                auto who = inv.caller();
                CHECK(who.has_value());
                if (!who) return unexpected(std::move(who).error());
                CHECK(who->kind == CallerKind::Admission);
                CHECK_EQ(who->runtime_instance, adm.target_runtime);
                CHECK(!who->module_instance.has_value());
                CHECK(who->admission_id.has_value() && *who->admission_id == adm.admission_id);
                return x + 1;
            });
        CHECK(sync_res.has_value() && *sync_res == 8);

        // Invalid UTF-8 target_runtime in LOGOS_CALLER_ADMISSION is still rejected with MODULE_ERROR.
        adm.invalid_utf8 = true;
        auto bad_who = ctx.services.caller();
        CHECK(!bad_who && bad_who.error().code == ErrorCode::Module);
        adm.invalid_utf8 = false;

        host.current.store(nullptr);
        provider::shared_destroy<Base>(raw);
    }
}

// [SPEC INTERFACE §2.5, §5.2; IFC-0503/0504/0507] A forgotten `RemoteRuntimeControl` and child handles
// (prepared call, RC subscription, materialized route) opened through its `route_set()` MUST be swept
// in strict phase order (`call -> sub -> route -> remote_rc`) during both `_MODULE_destroy()` and
// failed `_MODULE_init()`, with subsequent C++ wrapper destruction acting as a safe no-op.
TEST(entry_forgotten_remote_rc_swept_in_phase_order_on_destroy_and_failed_init) {
    struct RemoteTeardownMock {
        std::array<std::uint8_t, 32> root{};
        logos_runtime_control_vtable_t remote_vt{};
        std::mutex mu;
        std::vector<std::string> order;
        std::atomic<int> remote_releases{0};
        logos_subscription_id_t next_sub = 1;

        void note(const char* what) {
            std::lock_guard<std::mutex> lock(mu);
            order.emplace_back(what);
        }

        static logos_async_call_vtable_t* call_vt() {
            static logos_async_call_vtable_t vt = {
                kAsyncCallAbiVersion,
                sizeof(logos_async_call_vtable_t),
                [](logos_async_call_t*) {},
                [](logos_async_call_t*) {},
                [](logos_async_call_t* c) { static_cast<RemoteTeardownMock*>(c->state)->note("call"); },
            };
            return &vt;
        }

        static logos_route_vtable_t* route_vt() {
            static logos_route_vtable_t vt = {
                kRouteVtableAbiVersion,
                sizeof(logos_route_vtable_t),
                [](logos_route_handle_t*, const char*, const std::uint8_t*, std::size_t, std::uint8_t**,
                   std::size_t*) { return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0}; },
                [](logos_route_handle_t*, std::uint8_t*, std::size_t) {},
                [](logos_route_handle_t*, const char*, logos_event_handler_t, void*, logos_subscription_id_t*) {
                    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
                },
                [](logos_route_handle_t*, logos_subscription_id_t) { return ok_result(); },
                [](logos_route_handle_t* r) { static_cast<RemoteTeardownMock*>(r->state)->note("route"); },
                [](logos_route_handle_t*, const char*, const std::uint8_t*, std::size_t,
                   const logos_async_options_t*, const logos_async_callbacks_t*, logos_async_call_t*) {
                    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
                },
                [](logos_route_handle_t*, logos_route_end_handler_t, void*) { return ok_result(); },
                [](logos_route_handle_t*, logos_subscription_end_handler_t, void*) { return ok_result(); },
            };
            return &vt;
        }

        RemoteTeardownMock() {
            for (std::size_t i = 0; i < 32; ++i) root[i] = static_cast<std::uint8_t>(0x70 + i);
            remote_vt = kRcVtable;
            std::memcpy(remote_vt.schema_root, root.data(), 32);
            remote_vt.subscribe = [](const logos_runtime_control_binding_t* b, const char*, logos_event_handler_t,
                                     void*, logos_subscription_id_t* out_id) -> logos_result_t {
                auto* self = static_cast<RemoteTeardownMock*>(b->state);
                *out_id = self->next_sub++;
                return ok_result();
            };
            remote_vt.unsubscribe = [](const logos_runtime_control_binding_t* b,
                                       logos_subscription_id_t) -> logos_result_t {
                static_cast<RemoteTeardownMock*>(b->state)->note("sub");
                return ok_result();
            };
            remote_vt.materialize_route = [](const logos_runtime_control_binding_t* b, const char*,
                                             const std::uint8_t[32], const std::uint8_t*, std::size_t,
                                             logos_route_handle_t* out) -> logos_result_t {
                *out = logos_route_handle_t{route_vt(), b->state};
                return ok_result();
            };
            remote_vt.prepare_call = [](const logos_runtime_control_binding_t* b, const char*, const std::uint8_t*,
                                        std::size_t, const logos_async_options_t*, const logos_async_callbacks_t*,
                                        logos_async_call_t* out) -> logos_result_t {
                *out = logos_async_call_t{call_vt(), b->state};
                return ok_result();
            };
            remote_vt.release = [](logos_runtime_control_binding_t* b) {
                auto* self = static_cast<RemoteTeardownMock*>(b->state);
                self->note("remote_rc");
                self->remote_releases.fetch_add(1, std::memory_order_acq_rel);
            };
        }
    };

    struct HeldRemote {
        RemoteRuntimeControl conn;
        Result<PreparedCall> call = unexpected(Failure(ErrorCode::NotReady));
        Result<Subscription> sub = unexpected(Failure(ErrorCode::NotReady));
        Result<Route> route = unexpected(Failure(ErrorCode::NotReady));
        bool ok = false;

        void open_all(const Services& sv, const std::array<std::uint8_t, 32>& root) {
            const std::uint8_t ep[] = {0xa0};
            RouteSet local = RouteSet::create(sv);
            auto c = local.connect_remote(ep, root);
            if (!c) return;
            conn = std::move(*c);
            route = conn.route_set().materialize("r-1", std::array<std::uint8_t, 32>{}, kAnySchema);
            sub = conn.route_set().subscribe_rc_raw("ev", [](std::vector<std::uint8_t>) {});
            call = conn.route_set().prepare_rc_raw("m", ep, std::nullopt, [](Result<std::vector<std::uint8_t>>) {});
            ok = static_cast<bool>(conn) && route.has_value() && sub.has_value() && call.has_value();
        }
    };

    struct ModWithForgottenRemote final : Base {
        std::shared_ptr<HeldRemote> held;
        explicit ModWithForgottenRemote(std::shared_ptr<HeldRemote> h) : held(std::move(h)) {}
    };

    static RemoteTeardownMock* g_cur_remote = nullptr;
    auto wire_connect = [](Host& host, RemoteTeardownMock& rm) {
        g_cur_remote = &rm;
        host.rc_vtable.connect_remote = [](const logos_runtime_control_binding_t*, const std::uint8_t*, std::size_t,
                                           const std::uint8_t[32], logos_runtime_control_binding_t* out_binding,
                                           std::uint64_t* out_valid_until) -> logos_result_t {
            out_binding->vtable = &g_cur_remote->remote_vt;
            out_binding->state = g_cur_remote;
            *out_valid_until = 0u;
            return ok_result();
        };
    };

    // 1. Forgotten RemoteRuntimeControl + child handles swept in strict phase order during `_MODULE_destroy()`.
    for (const bool confined : {false, true}) {
        Host host;
        RemoteTeardownMock rm;
        logos_module_init_input_t in = make_input(host, /*publishes=*/false);
        wire_connect(host, rm);
        auto leaked_outside = std::make_shared<HeldRemote>();
        logos_module_context_t* raw = nullptr;
        const logos_result_t ir = provider::init_unconfigured_impl<Base>(
            &in, &raw, /*declares_events=*/false, confined,
            [&](const ModuleInit& init) -> Result<std::unique_ptr<Base>> {
                if (!confined) {
                    leaked_outside->open_all(init.services, rm.root);
                }
                return std::unique_ptr<Base>(std::make_unique<ModWithForgottenRemote>(leaked_outside));
            });
        CHECK(ir.code == LOGOS_OK && raw != nullptr);
        if (confined) {
            // In confined mode connect_remote is blocking, so invoke from a non-confined worker thread.
            std::thread([&] { leaked_outside->open_all(reinterpret_cast<Ctx*>(raw)->services, rm.root); }).join();
        }
        CHECK(leaked_outside->ok);

        // Even while `leaked_outside` still holds the C++ wrapper alive after `_MODULE_destroy()`,
        // destroy step 4 MUST have swept all 4 resources in exact phase order!
        provider::shared_destroy<Base>(raw);
        CHECK_EQ(rm.remote_releases.load(), 1);
        CHECK_EQ(rm.order.size(), 4u);
        if (rm.order.size() == 4u) {
            CHECK_EQ(rm.order[0], std::string("call"));
            CHECK_EQ(rm.order[1], std::string("sub"));
            CHECK_EQ(rm.order[2], std::string("route"));
            CHECK_EQ(rm.order[3], std::string("remote_rc"));
        }
        // Subsequent destruction of the forgotten C++ wrapper is a safe no-op (no double release).
        leaked_outside.reset();
        CHECK_EQ(rm.remote_releases.load(), 1);
    }

    // 2. Forgotten RemoteRuntimeControl + child handles swept in strict phase order on failed `_MODULE_init()`.
    for (const bool confined : {false, true}) {
        Host host;
        RemoteTeardownMock rm;
        logos_module_init_input_t in = make_input(host, /*publishes=*/false);
        wire_connect(host, rm);
        auto leaked_from_failed_init = std::make_shared<HeldRemote>();
        logos_module_context_t* raw = nullptr;
        const logos_result_t ir = provider::init_unconfigured_impl<Base>(
            &in, &raw, /*declares_events=*/false, confined,
            [&](const ModuleInit& init) -> Result<std::unique_ptr<Base>> {
                if (confined) {
                    std::thread([&] { leaked_from_failed_init->open_all(init.services, rm.root); }).join();
                } else {
                    leaked_from_failed_init->open_all(init.services, rm.root);
                }
                return unexpected(Failure(ErrorCode::NotReady, "init failed after connect_remote"));
            });
        CHECK(ir.code == LOGOS_ERR_NOT_READY && raw == nullptr);
        CHECK(leaked_from_failed_init->ok);
        CHECK_EQ(rm.remote_releases.load(), 1);
        CHECK_EQ(rm.order.size(), 4u);
        if (rm.order.size() == 4u) {
            CHECK_EQ(rm.order[0], std::string("call"));
            CHECK_EQ(rm.order[1], std::string("sub"));
            CHECK_EQ(rm.order[2], std::string("route"));
            CHECK_EQ(rm.order[3], std::string("remote_rc"));
        }
        leaked_from_failed_init.reset();
        CHECK_EQ(rm.remote_releases.load(), 1);
    }
    g_cur_remote = nullptr;
}

}  // namespace
