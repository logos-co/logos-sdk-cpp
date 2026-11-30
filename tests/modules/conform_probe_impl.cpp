// tests/modules/conform_probe_impl.cpp: shared-mode C++ provider for conform_probe_module (C3 conformance).
#include "conform_probe_module.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#if LOGOS_SDK_EXCEPTIONS
#include <stdexcept>
#endif
#include <vector>

namespace {

using namespace logos::sdk;
using logos::module::ConformProbeModuleBase;

class ConformProbeModule final : public ConformProbeModuleBase {
public:
    explicit ConformProbeModule(const ModuleInit& init) : services_(init.services) {}

    Result<::conform_probe::Capabilities_response> capabilities(
        Invocation& inv, const ::conform_probe::Capabilities_request& req) override {
        (void)inv;
        (void)req;
        ::conform_probe::Capabilities_response out;
        out.mode = ::conform_probe::Mode::Shared;
        out.async_api = false;
        out.probes = {
            ::conform_probe::Probe_kind::Publish,
            ::conform_probe::Probe_kind::Counts,
#if LOGOS_SDK_EXCEPTIONS
            ::conform_probe::Probe_kind::Panic,
#endif
        };
        return out;
    }

    Result<::conform_probe::Counts_response> counts(Invocation& inv,
                                                    const ::conform_probe::Counts_request& req) override {
        (void)inv;
        (void)req;
        ::conform_probe::Counts_response out;
        out.publish_refusals = publish_refusals_.load(std::memory_order_relaxed);
        out.last_publish_refusal_code = last_publish_refusal_code_.load(std::memory_order_relaxed);
        return out;
    }

    Result<::conform_probe::Hold_gate_response> hold_gate(Invocation& inv,
                                                          const ::conform_probe::Hold_gate_request& req) override {
        (void)inv;
        (void)req;
        return unexpected(Failure(ErrorCode::NotReady, "hold_gate requires confined mode"));
    }

    Result<::conform_probe::Lane_job_response> lane_job(Invocation& inv,
                                                        const ::conform_probe::Lane_job_request& req) override {
        (void)inv;
        (void)req;
        return unexpected(Failure(ErrorCode::NotReady, "lane_job requires confined mode"));
    }

    Result<::conform_probe::Publish_burst_response> publish_burst(
        Invocation& inv, const ::conform_probe::Publish_burst_request& req) override {
        const std::uint32_t sz = req.payload_size > 262144u ? 262144u : req.payload_size;
        std::vector<std::uint8_t> data(sz, static_cast<std::uint8_t>(0xAB));
        ::conform_probe::Publish_burst_response out;
        out.results.reserve(req.count);
        for (std::uint32_t i = 0; i < req.count; ++i) {
            ::conform_probe::Burst_event ev;
            ev.data = data;
            ev.seq = i;
            Result<void> r = req.scoped ? publish_scoped(inv, ev) : publish(services_, ev);
            if (r) {
                ++out.accepted;
                out.results.push_back(0u);
            } else {
                const auto code = static_cast<std::uint32_t>(r.error().code);
                ++out.refused;
                out.results.push_back(code);
                publish_refusals_.fetch_add(1, std::memory_order_relaxed);
                last_publish_refusal_code_.store(code, std::memory_order_relaxed);
            }
        }
        return out;
    }

    Result<::conform_probe::Release_gate_response> release_gate(
        Invocation& inv, const ::conform_probe::Release_gate_request& req) override {
        (void)inv;
        (void)req;
        ::conform_probe::Release_gate_response out;
        out.released_waiters = 0u;
        return out;
    }

    Result<::conform_probe::Trigger_panic_response> trigger_panic(
        Invocation& inv, const ::conform_probe::Trigger_panic_request& req) override {
        (void)inv;
        (void)req;
#if LOGOS_SDK_EXCEPTIONS
        throw std::runtime_error("SECRET panic payload must never leak");
#else
        return unexpected(Failure(ErrorCode::NotReady, "exceptions disabled"));
#endif
    }

private:
    Services services_;
    std::atomic<std::uint64_t> publish_refusals_{0};
    std::atomic<std::uint32_t> last_publish_refusal_code_{0};
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<ConformProbeModuleBase>> create_conform_probe_module(
    const ::logos::sdk::ModuleInit& init) {
    return std::unique_ptr<ConformProbeModuleBase>(new ConformProbeModule(init));
}

}  // namespace module
}  // namespace logos
