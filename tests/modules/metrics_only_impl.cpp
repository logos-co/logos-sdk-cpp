// tests/modules/metrics_only_impl.cpp: shared-mode C++ provider for metrics_only_module (C3 conformance).
#include "metrics_only_module.hpp"

#include <atomic>
#include <cstdint>
#include <memory>

namespace {

using namespace logos::sdk;
using logos::module::MetricsOnlyModuleBase;

class MetricsOnlyModule final : public MetricsOnlyModuleBase {
public:
    Result<::metrics_provider::Snapshot_response> snapshot(Invocation& inv,
                                                           const ::metrics_provider::Snapshot_request& req) override {
        (void)inv;
        (void)req;
        ::metrics_provider::Snapshot_response out;
        out.count = snapshots_.fetch_add(1, std::memory_order_relaxed) + 1;
        return out;
    }

private:
    std::atomic<std::uint64_t> snapshots_{0};
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<MetricsOnlyModuleBase>> create_metrics_only_module(
    const ::logos::sdk::ModuleInit& init) {
    (void)init;
    return std::unique_ptr<MetricsOnlyModuleBase>(new MetricsOnlyModule());
}

}  // namespace module
}  // namespace logos
