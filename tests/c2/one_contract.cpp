// [SPEC RUNTIME l.873-880] [DECISIONS G1416] A generated client is for one contract: a module's client
// has the calls, the subscriptions and the roots of the module's own contract, and an interface's client,
// rendered from the interface's own description, has the interface's. All of them fit into one file.
#include "fetch_fake_module_client.hpp"
#include "gauge_client.hpp"
#include "lcn_NS_storage_fetch_client.hpp"
#include "metrics_provider_client.hpp"
#include "pair_gauge_client.hpp"
#include "pair_module_client.hpp"
#include "quiet_module_client.hpp"
#include "sensor_module_client.hpp"

#include <algorithm>
#include <cstdio>

namespace {

using ::logos::client::FetchFakeModuleClient;
using ::logos::client::GaugeClient;
using ::logos::client::LcnNSStorageFetchClient;
using ::logos::client::MetricsProviderClient;
using ::logos::client::PairGaugeClient;
using ::logos::client::PairModuleClient;
using ::logos::client::QuietModuleClient;
using ::logos::client::SensorModuleClient;

template <class C>
concept HasConfigure = requires(const C& c, const ::sensor::control::Configure_request& r) {
    c.configure(r);
    C::method_root_configure;
};
template <class C>
concept HasSnapshotCall = requires(const C& c, const ::metrics_provider::Snapshot_request& r) { c.snapshot(r); };
template <class C>
concept HasSnapshotRoot = requires { C::method_root_snapshot; };
template <class C>
concept HasReadinessEvent =
    requires(const C& c, void (*f)(const ::lcn::storage_fetch::Fetch_readiness_changed_event&)) {
        c.subscribe_fetch_readiness_changed_event(f);
    };
template <class C>
concept HasReadinessRoot = requires { C::event_root_fetch_readiness_changed_event; };

static_assert(HasConfigure<SensorModuleClient>);
static_assert(!HasSnapshotCall<SensorModuleClient>, "a module's client has a call of its interface");
static_assert(!HasSnapshotRoot<SensorModuleClient>, "a module's client has a method root of its interface");
static_assert(!HasReadinessEvent<FetchFakeModuleClient>, "a module's client has a subscription of its interface");
static_assert(!HasReadinessRoot<FetchFakeModuleClient>, "a module's client has an event root of its interface");

static_assert(!HasConfigure<MetricsProviderClient>);
static_assert(HasSnapshotCall<MetricsProviderClient>);
static_assert(HasSnapshotRoot<MetricsProviderClient>);
static_assert(HasReadinessEvent<LcnNSStorageFetchClient>);
static_assert(HasReadinessRoot<LcnNSStorageFetchClient>);

// An interface with events only (INTERFACE l.2839).
template <class C>
concept HasLevelEvent = requires(const C& c, void (*f)(const ::gauge::Level_event&)) {
    c.subscribe_level_event(f);
    C::event_root_level_event;
};
static_assert(HasLevelEvent<GaugeClient>);

// Each has a supporting schema of its own, and a call.
static_assert(requires(const PairGaugeClient& c, const ::pair_gauge::Measure_request& r) { c.measure(r); });
static_assert(requires(const PairModuleClient& c, const ::pair::Tune_request& r) { c.tune(r); });

// Whether the client asks for a route to its own contract, with its own schema response.
template <class C>
bool asks_for_its_own() {
    const auto r = C::route_request();
    return r.contract_root == C::contract_root &&
           std::equal(r.schema_cbor.begin(), r.schema_cbor.end(), C::schema_response.begin(), C::schema_response.end());
}

}  // namespace

int main() {
    // quiet_module's contract declares nothing: its client has the request, and no call.
    const bool ok = SensorModuleClient::contract_root != MetricsProviderClient::contract_root &&
                    asks_for_its_own<SensorModuleClient>() && asks_for_its_own<MetricsProviderClient>() &&
                    asks_for_its_own<LcnNSStorageFetchClient>() && asks_for_its_own<GaugeClient>() &&
                    asks_for_its_own<PairGaugeClient>() && asks_for_its_own<PairModuleClient>() &&
                    asks_for_its_own<QuietModuleClient>();
    std::puts(ok ? "ok" : "FAIL: a client asks for another contract");
    return ok ? 0 : 1;
}
