// tests/fake_host.hpp: what a module's init needs from a Runtime: a Runtime Control binding that counts
// the failure reports, gives a route if the host has one and refuses the rest, the invocation access, and a
// publish callback if asked for.
#ifndef LOGOS_TESTS_FAKE_HOST_HPP
#define LOGOS_TESTS_FAKE_HOST_HPP

#include <logos/sdk/abi.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>

namespace fake_host {

using namespace logos::sdk;

// One `report_failure` call; completing it is left out, so its release comes with destroy's sweep.
struct ReportCall {
    std::atomic<int>* releases;
};

// A route that takes everything and keeps what is released on it, in order.
struct FakeRoute {
    std::mutex mu;
    std::string released;
    logos_subscription_id_t subs = 0;
    std::function<void()> on_release;  // inside the handle's release

    void note(const char* what) {
        std::lock_guard<std::mutex> lock(mu);
        released += what;
        released += ' ';
    }
};

inline const logos_async_call_vtable_t kRouteCallVtable = {
    kAsyncCallAbiVersion,
    sizeof(logos_async_call_vtable_t),
    [](logos_async_call_t*) {},
    [](logos_async_call_t*) {},
    [](logos_async_call_t* c) { static_cast<FakeRoute*>(c->state)->note("call"); },
};

inline const logos_route_vtable_t kRouteVtable = {
    kRouteVtableAbiVersion,
    sizeof(logos_route_vtable_t),
    [](logos_route_handle_t*, const char*, const std::uint8_t*, std::size_t, std::uint8_t**, std::size_t*) {
        return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
    },
    [](logos_route_handle_t*, std::uint8_t*, std::size_t) {},
    [](logos_route_handle_t* r, const char*, logos_event_handler_t, void*, logos_subscription_id_t* out) {
        *out = ++static_cast<FakeRoute*>(r->state)->subs;
        return ok_result();
    },
    [](logos_route_handle_t* r, logos_subscription_id_t) {
        static_cast<FakeRoute*>(r->state)->note("subscription");
        return ok_result();
    },
    [](logos_route_handle_t* r) {
        auto* route = static_cast<FakeRoute*>(r->state);
        if (route->on_release) route->on_release();
        route->note("route");
    },
    [](logos_route_handle_t* r, const char*, const std::uint8_t*, std::size_t, const logos_async_options_t*,
       const logos_async_callbacks_t*, logos_async_call_t* out) {
        *out = logos_async_call_t{&kRouteCallVtable, r->state};
        return ok_result();
    },
    [](logos_route_handle_t*, logos_route_end_handler_t, void*) { return ok_result(); },
    [](logos_route_handle_t*, logos_subscription_end_handler_t, void*) { return ok_result(); },
};

struct Host {
    std::atomic<int> reports{0};
    std::atomic<int> report_releases{0};
    std::atomic<int> calls{0};      // Runtime Control calls
    std::atomic<int> accesses{0};   // uses of the invocation access
    std::atomic<int> publishes{0};
    std::function<void()> on_publish;  // inside the callback
    std::atomic<const logos_invocation_context_t*> current{nullptr};  // what `current` gives
    logos_runtime_control_vtable_t rc_vtable{};
    logos_runtime_control_binding_t rc{};
    ReportCall report{&report_releases};
    FakeRoute* route = nullptr;  // what `materialize_route` gives
};

inline void report_submit(logos_async_call_t*) {}
inline void report_cancel(logos_async_call_t*) {}
inline void report_release(logos_async_call_t* c) {
    static_cast<ReportCall*>(c->state)->releases->fetch_add(1, std::memory_order_relaxed);
}
inline const logos_async_call_vtable_t kReportVtable = {
    kAsyncCallAbiVersion, sizeof(logos_async_call_vtable_t), &report_submit, &report_cancel, &report_release,
};

inline const logos_runtime_control_vtable_t kRcVtable = {
    kRuntimeControlVtableAbiVersion,
    sizeof(logos_runtime_control_vtable_t),
    {},
    [](const logos_runtime_control_binding_t* b, const char*, const std::uint8_t*, std::size_t, std::uint8_t**,
       std::size_t*) {
        static_cast<Host*>(b->state)->calls.fetch_add(1);
        return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
    },
    [](const logos_runtime_control_binding_t*, std::uint8_t*, std::size_t) {},
    [](const logos_runtime_control_binding_t*, const char*, logos_event_handler_t, void*, logos_subscription_id_t*) {
        return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
    },
    [](const logos_runtime_control_binding_t*, logos_subscription_id_t) { return ok_result(); },
    [](const logos_runtime_control_binding_t* b, const char*, const std::uint8_t[32], const std::uint8_t*, std::size_t,
       logos_route_handle_t* out) {
        auto* h = static_cast<Host*>(b->state);
        if (h->route == nullptr) return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
        *out = logos_route_handle_t{&kRouteVtable, h->route};
        return ok_result();
    },
    [](const logos_runtime_control_binding_t*, const std::uint8_t*, std::size_t, const std::uint8_t[32],
       logos_runtime_control_binding_t*, std::uint64_t*) {
        return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
    },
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

inline logos_module_init_input_t make_input(Host& h, bool publishes = false,
                                            std::array<std::uint8_t, 32> rc_schema_root = {}) {
    h.rc_vtable = kRcVtable;
    std::memcpy(h.rc_vtable.schema_root, rc_schema_root.data(), 32);
    h.rc = logos_runtime_control_binding_t{&h.rc_vtable, &h};
    logos_module_init_input_t in{};
    in.abi_version = kModuleInitAbiVersion;
    in.struct_size = sizeof(in);
    in.runtime_control = &h.rc;
    in.invocation_access.state = &h;
    in.invocation_access.current = [](void* s) -> const logos_invocation_context_t* {
        static_cast<Host*>(s)->accesses.fetch_add(1);
        return static_cast<Host*>(s)->current.load();
    };
    if (publishes) {
        in.publish_user_data = &h;
        in.publish = [](void* user_data, const char*, const std::uint8_t*, std::size_t) {
            auto* h = static_cast<Host*>(user_data);
            h->publishes.fetch_add(1);
            if (h->on_publish) h->on_publish();
            return LOGOS_OK;
        };
    }
    return in;
}

}  // namespace fake_host

#endif  // LOGOS_TESTS_FAKE_HOST_HPP
