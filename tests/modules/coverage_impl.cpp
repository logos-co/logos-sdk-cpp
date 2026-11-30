// tests/modules/coverage_impl.cpp: shared-mode C++ provider for coverage_module (C3 conformance).
#include "coverage_module.hpp"

#include <memory>

namespace {

using namespace logos::sdk;
using logos::module::CoverageModuleBase;

class CoverageModule final : public CoverageModuleBase {
public:
    Result<::coverage::Mark_response> mark(Invocation& inv, const ::coverage::Mark_request& req) override {
        (void)inv;
        (void)req;
        ::coverage::Mark_response out;
        out.accepted = true;
        return out;
    }
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<CoverageModuleBase>> create_coverage_module(const ::logos::sdk::ModuleInit& init) {
    (void)init;
    return std::unique_ptr<CoverageModuleBase>(new CoverageModule());
}

}  // namespace module
}  // namespace logos
