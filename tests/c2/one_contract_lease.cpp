// [ROUTE-LEASE R1, R9] [DECISIONS G1416] A lease for an interface, over the mock Runtime: the client rendered from
// the interface's own description asks for the interface's root, its route is made with the interface's
// schema response, and its calls go out. Beside it the module's own client has a lease of its own.
#include "lcn_NS_storage_fetch_client.hpp"
#include "metrics_provider_client.hpp"
#include "sensor_module_client.hpp"

#include "lease_mock.hpp"

#include <logos/sdk/gen/logos_runtime_control.hpp>

#include <optional>
#include <vector>

using namespace lease_mock;
using ::logos::client::LcnNSStorageFetchClient;
using ::logos::client::MetricsProviderClient;
using ::logos::client::SensorModuleClient;

namespace {

// The establish request `i` names `Client`'s contract, and the handle `i` was made with it.
template <class Client>
void is_for(MockRc& rc, std::size_t i) {
    std::lock_guard<std::mutex> lock(rc.mu);
    CHECK(i < rc.asked.size() && i < rc.materialized.size());
    if (i >= rc.asked.size() || i >= rc.materialized.size()) return;
    auto request = decode<::logos::runtime_control::Establish_route_request>(rc.asked[i]);
    CHECK(request.has_value());
    CHECK(request.has_value() && request->contract.schema_root == Client::contract_root);
    CHECK(rc.materialized[i].root == Client::contract_root);
    CHECK(rc.materialized[i].schema ==
          std::vector<std::uint8_t>(Client::schema_response.begin(), Client::schema_response.end()));
}

}  // namespace

TEST(a_lease_for_an_interface_asks_for_the_interface) {
    Fixture f;
    auto lease = f.routes.lease(MetricsProviderClient::route_request(), f.options());
    CHECK(lease.has_value());
    if (!lease) return;
    MetricsProviderClient metrics(*lease);
    std::optional<std::uint64_t> count;
    auto call = metrics.prepare_snapshot({}, std::nullopt, [&](Result<::metrics_provider::Snapshot_response> r) {
        if (r) count = r->count;
    });
    CHECK(call.has_value());
    is_for<MetricsProviderClient>(f.rc, 0);
    MockHandle& h = f.rc.handle(0);
    CHECK_EQ(h.prepared.size(), 1u);
    if (!call || h.prepared.empty()) return;
    CHECK_EQ(h.prepared[0].method, std::string("snapshot"));
    ::metrics_provider::Snapshot_response seven;
    seven.count = 7;
    const auto bytes = encode_unchecked(seven);
    h.prepared[0].complete(h.prepared[0].user_data, answer_ok(), bytes.data(), bytes.size(), logos_response_owner_t{});
    CHECK(eventually([&] { return count.has_value(); }));
    CHECK_EQ(count.value_or(0), 7u);
    call->release();
}

TEST(an_interface_with_events_too) {
    Fixture f;
    auto lease = f.routes.lease(LcnNSStorageFetchClient::route_request(), f.options());
    CHECK(lease.has_value());
    if (!lease) return;
    LcnNSStorageFetchClient fetch(*lease);
    auto sub = fetch.subscribe_fetch_readiness_changed_event([](const auto&) {});
    CHECK(sub.has_value());
    is_for<LcnNSStorageFetchClient>(f.rc, 0);
    CHECK_EQ(f.rc.handle(0).subscriptions(), 1u);
}

// A consumer of a module and of its interface has two leases, each for its own contract.
TEST(a_module_and_its_interface_have_a_lease_each) {
    Fixture f;
    auto own = f.routes.lease(SensorModuleClient::route_request(), f.options());
    auto other = f.routes.lease(MetricsProviderClient::route_request(), f.options());
    CHECK(own.has_value() && other.has_value());
    if (!own || !other) return;
    CHECK(own->route().has_value());
    CHECK(other->route().has_value());
    CHECK_EQ(f.rc.establishes.load(), 2);
    is_for<SensorModuleClient>(f.rc, 0);
    is_for<MetricsProviderClient>(f.rc, 1);
}

CHECK_MAIN("one contract, leases")
