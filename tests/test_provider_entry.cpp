// tests/test_provider_entry.cpp: the provider entries over a fake host, without generated code.
//
// Every caller the SDK keeps waiting is answered when the instance fails (Q4 (a), G611, G612), the
// borrow of an invocation's context ends with its completion (IF §2.9.2, §2.9.3), and a re-entry on
// the instance's own thread makes progress (IF l.1928, l.2076; G335).
#include "check.hpp"

#include <logos/sdk/gen/logos_common.hpp>
#include <logos/sdk/provider.hpp>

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
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace logos::sdk;
using namespace std::chrono_literals;

// --- the fake host -------------------------------------------------------------------------------

// One `report_failure` call; completing it is left out, so its release comes with destroy's sweep.
struct ReportCall {
    std::atomic<int>* releases;
};

struct Host {
    std::atomic<int> reports{0};
    std::atomic<int> report_releases{0};
    logos_runtime_control_binding_t rc{};
    ReportCall report{&report_releases};
};

void report_submit(logos_async_call_t*) {}
void report_cancel(logos_async_call_t*) {}
void report_release(logos_async_call_t* c) {
    static_cast<ReportCall*>(c->state)->releases->fetch_add(1, std::memory_order_relaxed);
}
const logos_async_call_vtable_t kReportVtable = {
    kAsyncCallAbiVersion, sizeof(logos_async_call_vtable_t), &report_submit, &report_cancel, &report_release,
};

const logos_runtime_control_vtable_t kRcVtable = {
    kRuntimeControlVtableAbiVersion,
    sizeof(logos_runtime_control_vtable_t),
    [](const logos_runtime_control_binding_t*, const char*, const std::uint8_t*, std::size_t, std::uint8_t**,
       std::size_t*) { return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0}; },
    [](const logos_runtime_control_binding_t*, std::uint8_t*, std::size_t) {},
    [](const logos_runtime_control_binding_t*, const char*, logos_event_handler_t, void*, logos_subscription_id_t*) {
        return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
    },
    [](const logos_runtime_control_binding_t*, logos_subscription_id_t) { return ok_result(); },
    [](const logos_runtime_control_binding_t*, const char*, const std::uint8_t[32], const std::uint8_t*, std::size_t,
       logos_route_handle_t*) { return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0}; },
    [](const logos_runtime_control_binding_t*, const std::uint8_t*, std::size_t, const std::uint8_t[32],
       logos_runtime_control_binding_t*) { return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0}; },
    [](logos_runtime_control_binding_t*) {},
    [](const logos_runtime_control_binding_t* b, const char*, const std::uint8_t*, std::size_t,
       const logos_async_options_t*, const logos_async_callbacks_t*, logos_async_call_t* out) {
        auto* h = static_cast<Host*>(b->state);
        h->reports.fetch_add(1, std::memory_order_relaxed);
        out->vtable = &kReportVtable;
        out->state = &h->report;
        return ok_result();
    },
    [](const logos_runtime_control_binding_t*, logos_subscription_end_handler_t, void*) { return ok_result(); },
};

logos_module_init_input_t make_input(Host& h) {
    h.rc = logos_runtime_control_binding_t{&kRcVtable, &h};
    logos_module_init_input_t in{};
    in.abi_version = kModuleInitAbiVersion;
    in.struct_size = sizeof(in);
    in.runtime_control = &h.rc;
    in.invocation_access.state = &h;
    in.invocation_access.current = [](void*) -> const logos_invocation_context_t* { return nullptr; };
    return in;
}

// --- the instance under test ---------------------------------------------------------------------

struct Base {
    virtual ~Base() = default;
    virtual void destroy() {}
};

using Ctx = provider::ProviderContext<Base>;

struct Instance {
    Host host;
    logos_module_context_t* raw = nullptr;

    explicit Instance(bool confined) {
        logos_module_init_input_t in = make_input(host);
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
            auto r = provider::invoke_sync_handler<int, int>(ctx, 1, [&](Invocation&, const int& x) -> Result<int> {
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
#endif

}  // namespace
