// tests/host_bridge/test_app_bridge.cpp: a bridge as `lib.mkLogosCppHostBridge` writes it, for the descriptions of
// common's own bridge example (nix/checks.nix `testBridge`).
//
// The module is started and stopped through the table that an app registers, so by its real `_MODULE_init` and
// `_MODULE_destroy`; Runtime Control is the mock of `lease_mock.hpp`. What `host_bridge.hpp` does for every app is
// tested in test_host_bridge.cpp. Proves of the generated part:
// - the table is the module's, and the module starts with the app's object only, of which the process has one.
// - each route asks for its own contract and exactly the file's lists, in the order of the file's bindings, for calls,
//   publishing and subscribing alike; an empty list is sent as an empty one, which permits nothing.
// - `on_state` and the failures name the file's aliases, and a handle refused behind a facade has its hint.
// - the typed clients call and subscribe through the bridge's leases; the Runtime Control methods are the file's.
#include "app_bridge_host.hpp"

#include "app_bridge.hpp"
#include "lease_mock.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace lease_mock;
namespace host = logos::host;
namespace client = logos::client;
namespace rc = logos::runtime_control;
using host::AppBridge;
using std::chrono::milliseconds;

using Init = logos_result_t (*)(const logos_module_init_input_t*, logos_module_context_t**);
using Destroy = void (*)(logos_module_context_t*);
using Root = std::array<std::uint8_t, 32>;

// The symbol of the table that the app registers, as the Runtime looks one up.
template <class Fn>
Fn symbol(const logos_runtime_native_binding_t& b, std::string_view name) {
    for (std::size_t i = 0; i < b.symbol_count; ++i)
        if (b.symbols[i].name == name) return reinterpret_cast<Fn>(b.symbols[i].address);
    return nullptr;
}

// The Runtime Control calls that are not a route's: what was asked, and an answer to it.
struct Other {
    std::mutex mu;
    std::vector<std::string> asked;
    std::vector<std::uint8_t> params, answer;
} g_other;

// The contract whose handles are refused, if any.
std::optional<Root> g_refused;

struct App {
    std::atomic<std::uint64_t> now{kT0};
    MockRc rc;
    logos_runtime_control_vtable_t table = *MockRc::vtable();
    std::unique_ptr<AppBridge> bridge;
    logos_module_context_t* module = nullptr;
    std::mutex mu;
    std::vector<std::string> told;  // the aliases that `on_state` named

    App() {
        rc.clock = &now;
        g_refused.reset();
        table.materialize_route = [](const logos_runtime_control_binding_t* b, const char* id, const std::uint8_t root[32],
                                     const std::uint8_t* schema, std::size_t n, logos_route_handle_t* out) {
            if (g_refused.has_value() && std::equal(g_refused->begin(), g_refused->end(), root)) {
                return answer_code(LOGOS_ERR_NOT_AUTHORISED);
            }
            return MockRc::vtable()->materialize_route(b, id, root, schema, n, out);
        };
        // As the mock's, but a method that is no route's is answered from `g_other`.
        table.call = [](const logos_runtime_control_binding_t* b, const char* m, const std::uint8_t* p, std::size_t n,
                        std::uint8_t** out, std::size_t* out_n) {
            if (std::string_view(m).ends_with("_route")) return MockRc::vtable()->call(b, m, p, n, out, out_n);
            const std::lock_guard<std::mutex> lock(g_other.mu);
            g_other.asked.emplace_back(m);
            g_other.params.assign(p, p + n);
            *out_n = g_other.answer.size();
            *out = new std::uint8_t[g_other.answer.size()];
            std::memcpy(*out, g_other.answer.data(), g_other.answer.size());
            return answer_ok();
        };
        // The Runtime Control contract that the module was made for, which its `_MODULE_init` compares.
        const auto& root = logos::sdk::gen::desc_app_bridge::expected_rc_schema_root;
        std::copy(root.begin(), root.end(), table.schema_root);
        rc.binding.vtable = &table;
    }
    ~App() {
        stop();
        bridge.reset();
    }
    Result<std::unique_ptr<AppBridge>> make() {
        host::BridgeCallbacks cb;
        cb.on_state = [this](std::string_view alias, const host::BindingState&) {
            const std::lock_guard<std::mutex> lock(mu);
            told.emplace_back(alias);
        };
        host::BridgeOptions o;
        o.period = milliseconds(2);
        o.clock = [this] { return now.load(); };
        return AppBridge::create(std::move(cb), std::move(o));
    }
    bool create() {
        auto b = make();
        CHECK(b.has_value());
        if (b) bridge = std::move(*b);
        return bridge != nullptr;
    }
    // The Runtime's part, over the table that it was given.
    logos_error_code_t start(const logos_runtime_native_binding_t& b = lcn_app_bridge_static_binding) {
        logos_module_init_input_t in{};
        in.abi_version = kModuleInitAbiVersion;
        in.struct_size = sizeof in;
        in.runtime_control = &rc.binding;
        // Of a call that the module is asked to do: this one has no methods.
        in.invocation_access.state = this;
        in.invocation_access.current = [](void*) -> const logos_invocation_context_t* { return nullptr; };
        const Init init = symbol<Init>(b, "logos_app_bridge_MODULE_init");
        CHECK(init != nullptr);
        return init(&in, &module).code;
    }
    void stop() {
        if (module != nullptr) symbol<Destroy>(lcn_app_bridge_static_binding, "logos_app_bridge_MODULE_destroy")(module);
        module = nullptr;
    }
    // The request for the route of the binding with this contract.
    std::optional<rc::Establish_route_request> asked(const Root& contract) {
        const std::lock_guard<std::mutex> lock(rc.mu);
        for (const auto& bytes : rc.asked) {
            auto r = decode<rc::Establish_route_request>(bytes);
            CHECK(r.has_value());
            if (r && r->contract.schema_root == contract) return *r;
        }
        return std::nullopt;
    }
    // The handle of that route.
    MockHandle* handle(const Root& contract) {
        const std::lock_guard<std::mutex> lock(rc.mu);
        for (std::size_t i = rc.materialized.size(); i-- > 0;)
            if (rc.materialized[i].root == contract) return &rc.handles[i];
        return nullptr;
    }
};

using Meter = client::MeterModuleClient;
using Probe = client::ConformProbeClient;
using Ledger = client::LedgerModuleClient;
using Sensor = client::SensorModuleClient;

std::vector<Root> sorted(std::vector<Root> roots) {
    std::sort(roots.begin(), roots.end());
    return roots;
}

}  // namespace

TEST(app_bridge_table_is_its_modules) {
    App app;
    CHECK(app.create());
    const logos_runtime_native_binding_t& b = app.bridge->binding();
    CHECK(&b == &lcn_app_bridge_static_binding);
    CHECK_EQ(std::string(b.binding), "app_bridge");
    const auto name = symbol<const char* (*)()>(b, "logos_app_bridge_MODULE_name");
    CHECK(name != nullptr && std::string(name()) == "app_bridge");
}

TEST(app_bridge_module_needs_the_apps_object) {
    App app;
    CHECK_EQ(static_cast<int>(app.start()), static_cast<int>(LOGOS_ERR_NOT_READY));
    CHECK(app.module == nullptr);
    CHECK(app.create());
    CHECK_EQ(static_cast<int>(app.start()), static_cast<int>(LOGOS_OK));
    CHECK(app.bridge->wait_ready(milliseconds(10'000)).has_value());
}

TEST(app_bridge_asks_for_exactly_what_the_file_lists) {
    App app;
    CHECK(app.create());
    CHECK_EQ(static_cast<int>(app.start()), static_cast<int>(LOGOS_OK));
    CHECK(app.bridge->wait_ready(milliseconds(10'000)).has_value());
    CHECK_EQ(app.rc.establishes.load(), 4);

    struct Want {
        Root contract;
        std::vector<Root> methods, events;
    };
    const Want want[] = {
        {Meter::contract_root, {Meter::method_root_read}, {Meter::event_root_changed_event}},
        {Probe::contract_root, {Probe::method_root_counts}, {}},
        // Without `seal`, whose payload is marked: the provider is on another Runtime.
        {Ledger::contract_root,
         {Ledger::method_root_post, Ledger::method_root_probe, Ledger::method_root_wait},
         {Ledger::event_root_posted_event}},
        {Sensor::contract_root, {Sensor::method_root_configure}, {}},
    };
    for (const Want& w : want) {
        const auto r = app.asked(w.contract);
        CHECK(r.has_value());
        if (!r) continue;
        CHECK(r->access.methods == sorted(w.methods));
        CHECK(r->access.publish_events == sorted(w.events));
        CHECK(r->access.subscribe_events == sorted(w.events));
        CHECK(!r->provider.has_value());
    }
}

TEST(app_bridge_is_one_in_a_process) {
    App app;
    CHECK(app.create());
    const auto second = app.make();
    CHECK(!second.has_value() && second.error().code == ErrorCode::NotReady);
    app.bridge.reset();
    CHECK(app.create());
}

TEST(app_bridge_names_its_bindings_by_the_files_aliases) {
    App app;
    CHECK(app.create());
    CHECK_EQ(static_cast<int>(app.start()), static_cast<int>(LOGOS_OK));
    CHECK(eventually([&] {
        const std::lock_guard<std::mutex> lock(app.mu);
        return app.told.size() == 4;
    }));
    const std::lock_guard<std::mutex> lock(app.mu);
    std::sort(app.told.begin(), app.told.end());
    CHECK(app.told == (std::vector<std::string>{"ledger", "meter", "probe", "sensor"}));
}

TEST(app_bridge_hints_at_a_missing_address_only_behind_a_facade) {
    const std::string hint = "; the listener's address may be missing from the app's rules";
    for (const auto& [contract, alias] : {std::pair<Root, std::string>(Ledger::contract_root, "ledger"),
                                          std::pair<Root, std::string>(Meter::contract_root, "meter")}) {
        App app;
        g_refused = contract;
        CHECK(app.create());
        CHECK_EQ(static_cast<int>(app.start()), static_cast<int>(LOGOS_OK));
        const auto r = app.bridge->wait_ready(milliseconds(10'000));
        CHECK(!r.has_value() && r.error().code == ErrorCode::NotAuthorised);
        const std::string text = r.has_value() ? "" : r.error().message.value_or("");
        CHECK_EQ(text.substr(0, text.find(':')), alias);
        CHECK_EQ(text.ends_with(hint), alias == "ledger");
    }
}

TEST(app_bridge_accessors_are_the_bindings_clients) {
    App app;
    CHECK(app.create());
    static_assert(std::is_same_v<decltype(app.bridge->meter()), Meter>);
    static_assert(std::is_same_v<decltype(app.bridge->probe()), Probe>);
    static_assert(std::is_same_v<decltype(app.bridge->ledger()), Ledger>);
    static_assert(std::is_same_v<decltype(app.bridge->sensor()), Sensor>);
    // Before the module runs a call is refused, and does not wait.
    CHECK_EQ(static_cast<int>(app.bridge->meter().read({}).error().code), static_cast<int>(LOGOS_ERR_NOT_READY));
    CHECK_EQ(static_cast<int>(app.start()), static_cast<int>(LOGOS_OK));
    CHECK(app.bridge->wait_ready(milliseconds(10'000)).has_value());

    // Each goes to the handle of its own route, so an accessor with another binding's lease shows.
    const auto calls = [&](const Root& contract) {
        MockHandle* h = app.handle(contract);
        CHECK(h != nullptr);
        return h != nullptr ? h->calls.load() : -1;
    };
    // The mock's answer is no response of theirs; that the call arrived is what counts.
    (void)app.bridge->meter().read({});
    CHECK_EQ(calls(Meter::contract_root), 1);
    CHECK_EQ(calls(Probe::contract_root), 0);
    (void)app.bridge->probe().counts({});
    CHECK_EQ(calls(Probe::contract_root), 1);
    (void)app.bridge->ledger().probe({});
    CHECK_EQ(calls(Ledger::contract_root), 1);
    (void)app.bridge->sensor().configure({});
    CHECK_EQ(calls(Sensor::contract_root), 1);
    CHECK_EQ(calls(Meter::contract_root), 1);
}

TEST(app_bridge_makes_a_typed_call_and_hears_an_event) {
    App app;
    CHECK(app.create());
    CHECK_EQ(static_cast<int>(app.start()), static_cast<int>(LOGOS_OK));
    CHECK(app.bridge->wait_ready(milliseconds(10'000)).has_value());
    MockHandle* h = app.handle(Meter::contract_root);
    CHECK(h != nullptr);
    if (h == nullptr) return;

    std::atomic<std::uint64_t> value{0};
    auto call = app.bridge->meter().prepare_read({.channel = 3}, std::nullopt,
                                                 [&](Result<::meter::Read_response> r) { if (r) value = r->reading.value; });
    CHECK(call.has_value());
    if (call) {
        CHECK(call->submit().has_value());
        const auto answer = encode_unchecked(::meter::Read_response{"volt", {std::nullopt, 42}});
        MockCall& c = h->prepared.at(0);
        CHECK_EQ(c.method, "read");
        c.complete(c.user_data, answer_ok(), answer.data(), answer.size(), logos_response_owner_t{});
        CHECK_EQ(value.load(), 42u);
    }

    std::atomic<std::uint64_t> heard{0};
    auto sub = app.bridge->meter().subscribe_changed_event([&](const ::meter::Changed_event& e) { heard = e.value; });
    CHECK(sub.has_value());
    h->deliver(encode_unchecked(::meter::Changed_event{7}));
    CHECK(eventually([&] { return heard.load() == 7; }));
}

TEST(app_bridge_calls_without_waiting) {
    App app;
    CHECK(app.create());
    CHECK_EQ(static_cast<int>(app.start()), static_cast<int>(LOGOS_OK));
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    MockHandle* const h = app.handle(Meter::contract_root);
    CHECK(h != nullptr);
    if (h == nullptr) return;
    std::atomic<std::uint64_t> value{0};
    std::atomic<int> failed{0};
    const auto on_answer = [&](Result<::meter::Read_response> r) {
        if (r) value = r->reading.value;
        failed.fetch_add(r ? 0 : 1);
    };
    host::Call call, other;
    {
        const host::WindowThread window;
        auto made = app.bridge->calls().meter().read({.channel = 3}, on_answer);
        CHECK(made.has_value());
        if (made) call = std::move(*made);
        made = app.bridge->calls().meter().read({}, on_answer, 2'000);
        CHECK(made.has_value());
        if (made) other = std::move(*made);
    }
    MockCall* const first = h->prepared_call(0);
    MockCall* const second = h->prepared_call(1);
    CHECK(first != nullptr && second != nullptr);
    if (first == nullptr || second == nullptr) return;
    CHECK_EQ(first->method, "read");
    CHECK(first->answer(LOGOS_OK, encode_unchecked(::meter::Read_response{"volt", {std::nullopt, 42}})));
    CHECK_EQ(value.load(), 42u);
    CHECK(!call && other);
    other.end();
    CHECK(second->cancelled.load());
    CHECK(eventually([&] { return second->released.load(); }));
    CHECK_EQ(failed.load(), 0);
    // Exactly the file's methods.
    using Calls = decltype(app.bridge->calls());
    const auto ignore = [](const auto&) {};
    static_assert(requires(const Calls& c) { c.ledger().post({}, ignore); });
    static_assert(requires(const Calls& c) { c.probe().counts({}, nullptr); });
    static_assert(![]<class C>(const C*) {
        return requires(const C& c) { c.probe().capabilities({}, nullptr); };
    }(static_cast<Calls*>(nullptr)));
}

TEST(app_bridge_subscribes_without_waiting) {
    App app;
    CHECK(app.create());
    CHECK_EQ(static_cast<int>(app.start()), static_cast<int>(LOGOS_OK));
    CHECK(app.bridge->wait_ready(milliseconds(5000)).has_value());
    std::atomic<std::uint64_t> heard{0};
    host::Subscription sub;
    {
        const host::WindowThread window;
        auto made = app.bridge->events().meter().subscribe_changed_event(
            [&](const ::meter::Changed_event& e) { heard = e.value; }, [](ErrorCode) {}, 8);
        CHECK(made.has_value());
        if (made) sub = std::move(*made);
    }
    // The worker's own handle: the last one made for this contract.
    const auto& root = client::MeterModuleClient::contract_root;
    CHECK(eventually([&] {
        MockHandle* const h = app.handle(root);
        return h != nullptr && h->subscriptions() == 1;
    }));
    app.handle(root)->deliver(encode_unchecked(::meter::Changed_event{9}));
    CHECK(eventually([&] { return heard.load() == 9; }));
    // Exactly the file's bindings with events, and their named events.
    using Events = decltype(app.bridge->events());
    // GCC 13 does not read a generic lambda inside a requires-expression.
    const auto ignore = [](const auto&) {};
    static_assert(requires(const Events& e) { e.ledger().subscribe_posted_event(ignore); });
    static_assert(![]<class E>(const E*) { return requires(const E& e) { e.probe(); }; }(static_cast<Events*>(nullptr)));
    static_assert(![]<class E>(const E*) { return requires(const E& e) { e.sensor(); }; }(static_cast<Events*>(nullptr)));
}

TEST(app_bridge_calls_the_named_runtime_control_methods) {
    App app;
    CHECK(app.create());
    CHECK_EQ(static_cast<int>(app.bridge->runtime_control().list_modules({}).error().code),
             static_cast<int>(LOGOS_ERR_NOT_READY));
    CHECK_EQ(static_cast<int>(app.start()), static_cast<int>(LOGOS_OK));
    {
        const std::lock_guard<std::mutex> lock(g_other.mu);
        g_other.asked.clear();
        g_other.answer = encode_unchecked(rc::List_modules_response{});
    }
    rc::List_modules_request req;
    req.limit = 5;
    const auto r = app.bridge->runtime_control().list_modules(req);
    CHECK(r.has_value() && r->modules.empty());
    const std::lock_guard<std::mutex> lock(g_other.mu);
    CHECK_EQ(g_other.asked.size(), 1u);
    CHECK_EQ(g_other.asked.at(0), "list_modules");
    CHECK(g_other.params == encode_unchecked(req));
    // The file names no other: the class has no other method.
    using Control = decltype(app.bridge->runtime_control());
    static_assert(requires(const Control& c, const rc::Set_provider_export_request& q) { c.set_provider_export(q); });
    static_assert(![]<class C>(const C*) { return requires(const C& c) { c.list_routes({}); }; }(static_cast<Control*>(nullptr)));
}
