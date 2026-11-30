// tests/modules/meter_impl.cpp: shared-mode C++ provider for meter_module (C3 conformance).
#include "meter_module.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace {

using namespace logos::sdk;
using logos::module::MeterModuleBase;

std::string basename_of(const std::string& path) {
    if (path.empty()) return {};
    std::size_t end = path.size();
    while (end > 1 && path[end - 1] == '/') --end;
    const std::size_t pos = path.find_last_of('/', end - 1);
    if (pos == std::string::npos) return path.substr(0, end);
    return path.substr(pos + 1, end - pos - 1);
}

class MeterModule final : public MeterModuleBase {
public:
    explicit MeterModule(const ModuleInit& init) : services_(init.services), state_dir_(init.state_dir.value_or("")) {}

    Result<::meter::Read_response> read(Invocation& inv, const ::meter::Read_request& req) override {
        const std::uint64_t count = reads_.fetch_add(1, std::memory_order_relaxed) + 1;
        switch (req.channel) {
            case 13u:
                return unexpected(Failure(ErrorCode::Module, "channel thirteen"));
            case 14u: {
                // Violates `label: tstr .size (1..64)` so the provider boundary rejects it with MODULE_ERROR.
                ::meter::Read_response bad;
                bad.label = "";
                bad.reading.value = 140u;
                return bad;
            }
            case 15u: {
                ::meter::Changed_event ev;
                ev.value = 150u;
                auto pub = publish(services_, ev);
                if (!pub) return unexpected(std::move(pub).error());
                break;
            }
            case 16u:
                // Invalid status (OK as a Failure): normalized to MODULE_ERROR without diagnostics.
                return unexpected(Failure(ErrorCode::Ok, "invalid ok failure"));
            case 17u: {
                auto caller = inv.caller();
                if (!caller) return unexpected(std::move(caller).error());
                ::meter::Changed_event ev;
                ev.value = 170u;
                auto pub = publish_scoped(inv, ev);
                if (!pub) return unexpected(std::move(pub).error());
                ::meter::Read_response out;
                out.label = caller->module_instance.value_or(caller->runtime_instance);
                if (out.label.size() > 64u) out.label.resize(64u);
                if (out.label.empty()) out.label = "ch17";
                out.reading.value = 170u;
                return out;
            }
            case 18u: {
                auto caller = inv.caller();
                if (!caller) return unexpected(std::move(caller).error());
                ::meter::Read_response out;
                out.label = inv.is_cancelled() ? "cancelled" : "active";
                out.reading.value = 180u;
                return out;
            }
            case 20u: {
                ::meter::Read_response out;
                out.label = basename_of(state_dir_);
                if (out.label.empty()) out.label = "none";
                if (out.label.size() > 64u) out.label.resize(64u);
                out.reading.value = count;
                return out;
            }
            default:
                break;
        }
        ::meter::Read_response out;
        out.label = "ch" + std::to_string(req.channel);
        out.reading.value = static_cast<std::uint64_t>(req.channel) * 10u;
        return out;
    }

private:
    Services services_;
    std::string state_dir_;
    std::atomic<std::uint64_t> reads_{0};
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<MeterModuleBase>> create_meter_module(const ::logos::sdk::ModuleInit& init) {
    if (init.state_dir.has_value() && *init.state_dir == "/refuse") {
        return ::logos::sdk::unexpected(::logos::sdk::Failure(::logos::sdk::ErrorCode::Module, "refused state_dir"));
    }
    return std::unique_ptr<MeterModuleBase>(new MeterModule(init));
}

}  // namespace module
}  // namespace logos
