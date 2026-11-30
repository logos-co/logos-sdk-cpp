// tests/modules/sensor_confined_impl.cpp: confined + async-api C++ provider for sensor_module
// (proves confined + async_api works with typed C calls and full `lcn-conform` suite).
#include "sensor_module.hpp"

#include <atomic>
#include <cstdint>
#include <memory>

namespace {

using namespace logos::sdk;
using logos::module::SensorModuleBase;

class SensorConfinedModule final : public SensorModuleBase {
public:
    Task<Result<::sensor::control::Configure_response>> configure(
        Invocation inv, ::sensor::control::Configure_request req) override {
        (void)inv;
        limit_ = req.settings.limit;
        ++configured_;
        co_return ::sensor::control::Configure_response{};
    }

    Task<Result<::metrics_provider::Snapshot_response>> snapshot(
        Invocation inv, ::metrics_provider::Snapshot_request req) override {
        (void)inv;
        (void)req;
        ::metrics_provider::Snapshot_response out;
        out.count = configured_;
        co_return out;
    }

private:
    // Non-atomic state: confined mode guarantees single-thread access on the module thread.
    std::uint64_t limit_ = 0;
    std::uint64_t configured_ = 0;
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<SensorModuleBase>> create_sensor_module(const ::logos::sdk::ModuleInit& init) {
    (void)init;
    return std::unique_ptr<SensorModuleBase>(new SensorConfinedModule());
}

}  // namespace module
}  // namespace logos
