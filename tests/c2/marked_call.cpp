// tests/c2/marked_call.cpp: a generated typed entry of a marked method erases its locals (INTERFACE
// §1.4.1): `logos_ledger_module_CALL_ledger_Seal`, linked with `tests/test_secret_scan.cpp`.
#include "check.hpp"
#include "fake_host.hpp"
#include "secret_scan.hpp"

#include "ledger_module.hpp"

#include <logos/sdk/provider.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
logos_result_t logos_ledger_module_MODULE_init(const logos_module_init_input_t* input, logos_module_context_t** out);
void logos_ledger_module_MODULE_destroy(logos_module_context_t* module);
}

namespace {

using namespace logos::sdk;

bool g_fails = false;  // the instance, while `seal` runs

struct Ledger final : logos::module::LedgerModuleBase {
    Result<::ledger::Post_response> post(Invocation&, const ::ledger::Post_request&) override {
        return unexpected(Failure(ErrorCode::NotReady));
    }
    Result<::ledger::Probe_response> probe(Invocation&, const ::ledger::Probe_request&) override {
        return unexpected(Failure(ErrorCode::NotReady));
    }
    Result<::ledger::Seal_response> seal(Invocation& inv, const ::ledger::Seal_request& req) override {
        if (g_fails) inv.services().report_failure_deferred("other");
        ::ledger::Seal_response r;
        r.sealed = req.secret;
        return r;
    }
    Result<::ledger::Wait_response> wait(Invocation&, const ::ledger::Wait_request&) override {
        return unexpected(Failure(ErrorCode::NotReady));
    }
};

TEST(c2_marked_typed_call_erases_its_locals) {
    fake_host::Host host;
    const logos_module_init_input_t in = [&] {
        logos_module_init_input_t i =
            fake_host::make_input(host, false, gen::desc_ledger_module::expected_rc_schema_root);
        i.publish = [](void*, const char*, const std::uint8_t*, std::size_t) { return LOGOS_OK; };
        return i;
    }();
    logos_module_context_t* module = nullptr;
    CHECK(logos_ledger_module_MODULE_init(&in, &module).code == LOGOS_OK);
    const std::string secret = secret_scan::long_secret();
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(secret.data());

    secret_scan::start();
    logos_response_owner_t owner{};
    logos_bstr_size_1_256_t sealed = nullptr;
    std::size_t sealed_len = 0;
    const logos_result_t r =
        logos_ledger_module_CALL_ledger_Seal(module, &owner, bytes, secret.size(), &sealed, &sealed_len);
    const bool same = r.code == LOGOS_OK && std::string_view(reinterpret_cast<const char*>(sealed), sealed_len) == secret;
    if (owner.release != nullptr) owner.release(owner.state);
    CHECK_EQ(secret_scan::stop(), 0);
    CHECK(same);
    logos_ledger_module_MODULE_destroy(module);
}

// The entry of a shared module, too, answers MODULE_ERROR when the instance failed meanwhile (G790).
TEST(c2_typed_call_of_an_instance_that_fails_answers_module_error) {
    fake_host::Host host;
    logos_module_init_input_t in =
        fake_host::make_input(host, /*publishes=*/true, gen::desc_ledger_module::expected_rc_schema_root);
    logos_module_context_t* module = nullptr;
    CHECK(logos_ledger_module_MODULE_init(&in, &module).code == LOGOS_OK);
    const std::string secret = secret_scan::long_secret();
    logos_response_owner_t owner{};
    logos_bstr_size_1_256_t sealed = nullptr;
    std::size_t sealed_len = 0;
    g_fails = true;
    secret_scan::start();
    const logos_result_t r = logos_ledger_module_CALL_ledger_Seal(
        module, &owner, reinterpret_cast<const std::uint8_t*>(secret.data()), secret.size(), &sealed, &sealed_len);
    CHECK_EQ(secret_scan::stop(), 0);
    g_fails = false;
    CHECK(r.code == LOGOS_ERR_MODULE);
    CHECK(r.message != nullptr && std::string_view(r.message) == kFailedInstanceText);
    CHECK(owner.release == nullptr);
    logos_ledger_module_MODULE_destroy(module);
}

#if LOGOS_SDK_EXCEPTIONS
// Each `new` of the entry throws in turn. One that the erasing itself makes is caught there, and what it did
// not reach then stays: not counted.
TEST(c2_marked_typed_call_out_of_memory_erases_its_locals) {
    const std::string secret = secret_scan::long_secret();
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(secret.data());
    bool failed = true;
    for (int n = 1; n < 200 && failed; ++n) {
        fake_host::Host host;
        const logos_module_init_input_t in = [&] {
            logos_module_init_input_t i =
                fake_host::make_input(host, false, gen::desc_ledger_module::expected_rc_schema_root);
            i.publish = [](void*, const char*, const std::uint8_t*, std::size_t) { return LOGOS_OK; };
            return i;
        }();
        logos_module_context_t* module = nullptr;
        CHECK(logos_ledger_module_MODULE_init(&in, &module).code == LOGOS_OK);
        logos_response_owner_t owner{};
        logos_bstr_size_1_256_t sealed = nullptr;
        std::size_t sealed_len = 0;
        secret_scan::start();
        secret_scan::fail_new(n);
        const logos_result_t r =
            logos_ledger_module_CALL_ledger_Seal(module, &owner, bytes, secret.size(), &sealed, &sealed_len);
        failed = secret_scan::fail_new(0) == 0;
        if (owner.release != nullptr) owner.release(owner.state);
        const int left = secret_scan::stop();
        if (r.code != LOGOS_OK || !failed) CHECK_EQ(left, 0);
        logos_ledger_module_MODULE_destroy(module);
    }
    CHECK(!failed);
}
#endif

}  // namespace

namespace logos::module {

::logos::sdk::Result<std::unique_ptr<LedgerModuleBase>> create_ledger_module(const ::logos::sdk::ModuleInit&) {
    return std::unique_ptr<LedgerModuleBase>(std::make_unique<Ledger>());
}

}  // namespace logos::module

CHECK_MAIN("marked call")
