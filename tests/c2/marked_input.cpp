// tests/c2/marked_input.cpp: what a typed entry has converted of a request when a later field or
// element is refused is erased (INTERFACE §1.4.1, "partial processing on failure"). The converters
// are the same for a marked and an unmarked method, so the shapes module's, which have lists of text,
// stand for both. They have internal linkage, so the rendered source is included. Linked into
// `marked_call`.
#include "check.hpp"
#include "secret_scan.hpp"

#include "shapes_module_module.cpp"

#include <memory>
#include <string>

namespace {

using logos::sdk::ErrorCode;

template <class T>
void refused_and_erased(logos::sdk::provider::CInStep step, const T& in) {
    secret_scan::start();
    {
        const auto v = logos::sdk::provider::run_c_in(step, &in, 0);
        CHECK(!v && v.error().code == ErrorCode::InvalidParams);
    }
    CHECK_EQ(secret_scan::stop(), 0);
}

TEST(c2_partly_converted_input_is_erased) {
    const std::string secret = secret_scan::long_secret();
    const char* texts[] = {secret.c_str(), nullptr};

    logos_shapes_Names_t names{};
    names.items = texts;
    names.count = 2;
    refused_and_erased(&c_in_logos_shapes_Names_t, names);

    logos_shapes_Entry_AR_Dir_t dir{};
    dir.entries = texts;
    dir.entries_count = 2;
    dir.kind = "dir";
    dir.path = secret.c_str();
    refused_and_erased(&c_in_logos_shapes_Entry_AR_Dir_t, dir);

    dir.entries_count = 1;
    dir.kind = secret.c_str();
    dir.path = nullptr;
    refused_and_erased(&c_in_logos_shapes_Entry_AR_Dir_t, dir);
}

}  // namespace

namespace logos::module {

::logos::sdk::Result<std::unique_ptr<ShapesModuleBase>> create_shapes_module(const ::logos::sdk::ModuleInit&) {
    return ::logos::sdk::unexpected(::logos::sdk::Failure(::logos::sdk::ErrorCode::NotReady));
}

}  // namespace logos::module
