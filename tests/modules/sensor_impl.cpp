// tests/modules/sensor_impl.cpp: shared-mode C++ provider for sensor_module (C3 conformance).
#include "sensor_module.hpp"

#include <atomic>
#include <cstdint>
#include <memory>

namespace {

using namespace logos::sdk;
using logos::module::SensorModuleBase;

class SensorModule final : public SensorModuleBase {
public:
    Result<::sensor::control::Configure_response> configure(Invocation& inv,
                                                            const ::sensor::control::Configure_request& req) override {
        (void)inv;
        limit_.store(req.settings.limit, std::memory_order_relaxed);
        configured_.fetch_add(1, std::memory_order_relaxed);
        return ::sensor::control::Configure_response{};
    }

    Result<::metrics_provider::Snapshot_response> snapshot(Invocation& inv,
                                                           const ::metrics_provider::Snapshot_request& req) override {
        (void)inv;
        (void)req;
        ::metrics_provider::Snapshot_response out;
        out.count = configured_.load(std::memory_order_relaxed);
        return out;
    }

private:
    std::atomic<std::uint64_t> limit_{0};
    std::atomic<std::uint64_t> configured_{0};
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<SensorModuleBase>> create_sensor_module(const ::logos::sdk::ModuleInit& init) {
    (void)init;
    return std::unique_ptr<SensorModuleBase>(new SensorModule());
}

}  // namespace module
}  // namespace logos
