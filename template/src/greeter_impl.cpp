// src/greeter_impl.cpp: minimal Logos C++ module template implementation.
#include "greeter_module.hpp"

#include <memory>
#include <string>

namespace {

using namespace logos::sdk;
using logos::module::GreeterModuleBase;

class GreeterModule final : public GreeterModuleBase {
public:
    Result<::greeter::Greet_response> greet(Invocation&, const ::greeter::Greet_request& req) override {
        ::greeter::Greet_response resp;
        resp.greeting = "Hello, " + req.name + "!";
        return resp;
    }
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<GreeterModuleBase>> create_greeter_module(const ::logos::sdk::ModuleInit&) {
    return std::unique_ptr<GreeterModuleBase>(std::make_unique<GreeterModule>());
}

}  // namespace module
}  // namespace logos
