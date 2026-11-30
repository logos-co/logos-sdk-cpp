// tests/modules/tuner_impl.cpp: shared-mode C++ provider for tuner_module (C3 conformance).
#include "tuner_module.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace {

using namespace logos::sdk;
using logos::module::TunerModuleBase;

class TunerModule final : public TunerModuleBase {
public:
    TunerModule(const ::tuner::Config& cfg, std::uint64_t rev)
        : station_(cfg.station), volume_(cfg.volume), revision_(rev) {}

    Result<void> apply_configuration(const ::tuner::Config& cfg) override {
        if (cfg.station == "refuse") return unexpected(Failure(ErrorCode::Module, "refused station"));
        std::lock_guard<std::mutex> lock(mu_);
        station_ = cfg.station;
        volume_ = cfg.volume;
        ++applied_;
        return {};
    }

    Result<::radio::Now_response> now(Invocation& inv, const ::radio::Now_request& req) override {
        (void)inv;
        std::lock_guard<std::mutex> lock(mu_);
        ::radio::Now_response out;
        out.station = station_;
        out.volume = volume_;
        out.revision = revision_;
        out.applied = applied_;
        if (req.verbose.value_or(false)) out.band = ::radio::Band::Fm;
        return out;
    }

private:
    std::mutex mu_;
    std::string station_;
    std::uint32_t volume_ = 0;
    std::uint64_t revision_ = 0;
    std::uint64_t applied_ = 0;
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<TunerModuleBase>> create_tuner_module(const ::logos::sdk::ModuleInit& init,
                                                                           const ::tuner::Config& config) {
    if (config.station == "broken") {
        return ::logos::sdk::unexpected(::logos::sdk::Failure(::logos::sdk::ErrorCode::Module, "broken station"));
    }
    return std::unique_ptr<TunerModuleBase>(new TunerModule(config, init.configuration_revision.value_or(0u)));
}

}  // namespace module
}  // namespace logos
