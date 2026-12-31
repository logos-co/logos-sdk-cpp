// tests/host_bridge/names.cpp: a bridge whose aliases are C++ keywords or names that its class has for itself
// (nix/checks.nix `testBridgeNames`). Each accessor compiles and gives its own contract's client.
#include "names_host.hpp"

#include <iostream>
#include <type_traits>

namespace host = ::logos::host;
namespace client = ::logos::client;

int main() {
    auto made = host::Names::create();
    if (!made) return 1;
    host::Names& b = **made;
    static_assert(std::is_same_v<decltype(b.class_()), client::MeterModuleClient>);
    static_assert(std::is_same_v<decltype(b.create_()), client::SensorModuleClient>);
    static_assert(std::is_same_v<decltype(b.binding_()), client::ShapesModuleClient>);
    static_assert(std::is_same_v<decltype(b.wake_()), client::LedgerModuleClient>);
    static_assert(std::is_same_v<decltype(b.wait_ready_()), client::TunerModuleClient>);
    static_assert(std::is_same_v<decltype(b.runtime_control_()), client::CoverageModuleClient>);
    static_assert(std::is_same_v<decltype(b.on_worker_()), client::ConformProbeClient>);
    static_assert(std::is_same_v<decltype(b.end()), client::BeaconModuleClient>);
    static_assert(std::is_same_v<decltype(b.shared()), client::FetchFakeModuleClient>);
    static_assert(std::is_same_v<decltype(b.events_()), client::MetricsProviderClient>);
    static_assert(std::is_same_v<decltype(b.calls_()), client::LcnNSStorageFetchClient>);
    // The class's own members stay reachable under those names.
    static_assert(std::is_same_v<decltype(b.binding()), const logos_runtime_native_binding_t&>);
    b.wake();
    static_assert(std::is_same_v<decltype(b.events()), host::Names::Events>);
    static_assert(std::is_same_v<decltype(b.calls()), host::Names::Calls>);
    // In the classes of the events and the calls only a keyword is taken. `class` has no method, and no calls.
    static_assert(std::is_same_v<decltype(b.calls().calls()), host::Names::Calls::CallsCalls>);
    static_assert(![]<class C>(const C*) { return requires(const C& c) { c.class_(); }; }(
        static_cast<const host::Names::Calls*>(nullptr)));
    static_assert(std::is_same_v<decltype(b.events().class_()), host::Names::Events::ClassEvents>);
    static_assert(std::is_same_v<decltype(b.events().wake()), host::Names::Events::WakeEvents>);
    // No Runtime Control method was named, so there is no access to any.
    static_assert(![]<class B>(const B*) { return requires(const B& x) { x.runtime_control(); }; }(
        static_cast<const host::Names*>(nullptr)));
    const auto r = b.class_().read({});
    if (r || r.error().code != ::logos::sdk::ErrorCode::NotReady) return 1;
    std::cout << "ok\n";
}
