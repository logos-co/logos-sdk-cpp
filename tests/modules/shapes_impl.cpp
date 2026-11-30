// tests/modules/shapes_impl.cpp: shared-mode C++ provider for shapes_module (C3 conformance).
#include "shapes_module.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace logos::sdk;
using logos::module::ShapesModuleBase;

class ShapesModule final : public ShapesModuleBase {
public:
    Result<::shapes::Reflect_response> reflect(Invocation& inv, const ::shapes::Reflect_request& req) override {
        (void)inv;
        if (req.b == 13) return unexpected(Failure(ErrorCode::Module, "thirteen"));

        // Iterative reflection through the codec so a 1022-deep Tree chain uses O(1) stack on 512 KiB stacks.
        std::vector<std::uint8_t> bytes = encode_unchecked(req);
        auto v = cbor::decode(bytes);
        wipe(bytes);
        if (!v) return unexpected(module_error("failed to reflect request"));
        ::shapes::Reflect_response resp = from_checked<::shapes::Reflect_response>(*v);
        v->wipe_tree();

        if (req.b == 14) {
            // Violates `names = [* (tstr .size (1..8))]` so the provider boundary rejects it with MODULE_ERROR.
            resp.r = {"much too long"};
        } else if (req.b == 15) {
            // Wraps `u` one level deeper so a request at the depth limit overflows the response depth.
            ::shapes::Tree wrapped;
            wrapped.left.emplace(std::move(resp.u));
            resp.u = std::move(wrapped);
        }
        return resp;
    }

    Result<::shapes::Pick_response> pick(Invocation& inv, const ::shapes::Pick_request& req) override {
        (void)inv;
        ::shapes::Pick_response resp;
        if (req.kind() == ::shapes::Pick_request_KIND::Id) {
            const auto& id = std::get<::shapes::Pick_request_AR_Id>(req.arm);
            if (id.id == 0) {
                resp.arm.emplace<::shapes::Pick_response_AR_False>();
            } else {
                ::shapes::Entry_AR_File f;
                f.path = "/id/" + std::to_string(id.id);
                ::shapes::Pick_response_AR_True found;
                found.entry.arm = std::move(f);
                resp.arm = std::move(found);
            }
        } else {
            const auto& nm = std::get<::shapes::Pick_request_AR_Name>(req.arm);
            ::shapes::Entry_AR_Dir d;
            d.path = "/" + nm.name;
            d.entries = {nm.name, nm.name};
            ::shapes::Pick_response_AR_True found;
            found.entry.arm = std::move(d);
            resp.arm = std::move(found);
        }
        return resp;
    }

    Result<::shapes::Ping_response> ping(Invocation& inv, const ::shapes::Ping_request& req) override {
        (void)inv;
        (void)req;
        pings_.fetch_add(1, std::memory_order_relaxed);
        return ::shapes::Ping_response{};
    }

private:
    std::atomic<std::uint64_t> pings_{0};
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<ShapesModuleBase>> create_shapes_module(const ::logos::sdk::ModuleInit& init) {
    (void)init;
    return std::unique_ptr<ShapesModuleBase>(new ShapesModule());
}

}  // namespace module
}  // namespace logos
