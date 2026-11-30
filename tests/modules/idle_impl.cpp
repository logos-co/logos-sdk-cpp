// tests/modules/idle_impl.cpp: shared-mode C++ provider for idle_module (C3 conformance).
#include "idle_module.hpp"

#include <memory>

namespace {

using logos::module::IdleModuleBase;

class IdleModule final : public IdleModuleBase {};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<IdleModuleBase>> create_idle_module(const ::logos::sdk::ModuleInit& init) {
    (void)init;
    return std::unique_ptr<IdleModuleBase>(new IdleModule());
}

}  // namespace module
}  // namespace logos
