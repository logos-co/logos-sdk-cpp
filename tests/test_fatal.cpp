// Broken preconditions end the process (G613): one line to standard error, then abort. Each case runs
// in a child; the parent checks that the child aborted and wrote the fatal line.
#include <logos/sdk/executor.hpp>
#include <logos/sdk/expected.hpp>
#include <logos/sdk/failure.hpp>
#include <logos/sdk/host_bridge.hpp>
#include <logos/sdk/owner.hpp>
#include <logos/sdk/resume.hpp>
#include <logos/sdk/runtime.hpp>

#include "check.hpp"
#include "lease_mock.hpp"

#if defined(__unix__) || defined(__APPLE__) || defined(_WIN32)

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <run_self.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace sdk = logos::sdk;

namespace {

void no_release(void*) {}

// What the child wrote to standard error is what the case wants.
bool said(const std::string& err, const char* what, const char* never) {
    return err.find(std::string("logos-sdk-cpp: fatal: ") + what) != std::string::npos &&
           (never == nullptr || err.find(never) == std::string::npos);
}

#if defined(_WIN32)
[[noreturn]] void pause() {
    for (;;) Sleep(INFINITE);
}

// The number of the case that begins, within the test that runs.
int next_case() {
    static std::string test;
    static int number = 0;
    if (test != ::check::running()) {
        test = ::check::running();
        number = 0;
    }
    return ++number;
}

// The child is this program again: it runs the same test only (CHECK_ONLY), passes over the cases before this one
// and runs `body` of this one (FATAL_CASE). As on the other systems, true when it aborted after the fatal line.
template <class F>
bool dies(F body, const char* what, const char* never = nullptr) {
    const int number = next_case();
    if (const char* wanted = std::getenv("FATAL_CASE")) {
        if (std::atoi(wanted) != number) return true;
        body();
        std::_Exit(0);  // the precondition held: not what the case wants
    }
    static char err[4096];
    SetEnvironmentVariableA("CHECK_ONLY", ::check::running());
    SetEnvironmentVariableA("FATAL_CASE", std::to_string(number).c_str());
    const unsigned long code = run_self("", err, sizeof err);
    SetEnvironmentVariableA("CHECK_ONLY", nullptr);
    SetEnvironmentVariableA("FATAL_CASE", nullptr);
    const bool ok = code == RUN_SELF_ABORTED && said(err, what, never);
    if (!ok) std::printf("     child exit code %#lx, stderr: %s\n", code, err);
    return ok;
}
#else
// Runs `body` in a child; true when the child aborted after writing "logos-sdk-cpp: fatal: <what>", and
// nothing with `never` in it.
template <class F>
bool dies(F body, const char* what, const char* never = nullptr) {
    std::fflush(stdout);
    std::fflush(stderr);
    int fds[2];
    if (pipe(fds) != 0) return false;
    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], 2);
        body();
        _exit(0);  // the precondition held: not what the case wants
    }
    close(fds[1]);
    std::string err;
    char buf[256];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0) err.append(buf, static_cast<std::size_t>(n));
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    const bool ok = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT && said(err, what, never);
    if (!ok) std::printf("     child status %d, stderr: %s\n", status, err.c_str());
    return ok;
}
#endif

}  // namespace

#if LOGOS_SDK_EXCEPTIONS
// [SPEC INTERFACE l.375] An exception that ends the process in guarded code: its text is not written. The
// probe library has the cases of a library (`tests/probe/host.c`).
namespace {
constexpr char kToken[] = "PLANTED-TOKEN";

struct ThrowsWhenDropped {
    bool armed = true;
    ThrowsWhenDropped() = default;
    ThrowsWhenDropped(ThrowsWhenDropped&& o) noexcept : armed(std::exchange(o.armed, false)) {}
    ~ThrowsWhenDropped() {
        if (armed) throw_it();
    }
    static void throw_token() { throw std::runtime_error(kToken); }
    static void throw_it() noexcept { throw_token(); }
    void operator()() const {}
};
}  // namespace

TEST(an_exception_that_meets_terminate_is_not_written) {
    constexpr char kText[] = "std::terminate in guarded code";
    CHECK(dies([] {
        (void)sdk::install_terminate_handler(/*stays_loaded=*/true);
        (void)sdk::catch_all([] { ThrowsWhenDropped::throw_it(); });
    }, kText, kToken));
    // An author's closure that is dropped by an SDK thread, outside any call of it.
    CHECK(dies([] {
        (void)sdk::install_terminate_handler(/*stays_loaded=*/true);
        sdk::LazyServiceThread t;
        (void)t.post(sdk::Closure(ThrowsWhenDropped{}));
        for (;;) pause();
    }, kText, kToken));
    // On any other thread the handler before the SDK's decides.
    CHECK(dies([] {
        (void)sdk::install_terminate_handler(/*stays_loaded=*/true);
        sdk::detail::previous_terminate.store([] { sdk::detail::fatal("the handler before"); });
        ThrowsWhenDropped::throw_it();
    }, "the handler before"));
}
#endif

TEST(reading_the_side_an_expected_does_not_hold) {
    CHECK(dies([] {
        sdk::Expected<int, sdk::Failure> e = sdk::unexpected(sdk::Failure(sdk::ErrorCode::Module));
        (void)e.value();
    }, "Expected::value() on an error"));
    CHECK(dies([] {
        sdk::Expected<int, sdk::Failure> e = 1;
        (void)e.error();
    }, "Expected::error() on a value"));
    CHECK(dies([] {
        sdk::Expected<void, sdk::Failure> e;
        (void)e.error();
    }, "Expected::error() on a value"));
}

TEST(writing_over_an_owner_that_holds_a_response) {
    CHECK(dies([] {
        int state = 0;
        sdk::ResponseOwner o(logos_response_owner_t{&state, &no_release});
        (void)o.out();
    }, "ResponseOwner::out()"));
}

TEST(completing_or_awaiting_a_cell_twice) {
    CHECK(dies([] {
        sdk::SerialExecutor ex;
        sdk::CompletionCell<int> c(ex);
        (void)c.complete(1);
        (void)c.complete(2);
    }, "CompletionCell completed twice"));
    CHECK(dies([] {
        sdk::SerialExecutor ex;
        sdk::CompletionCell<int> c(ex);
        (void)c.operator co_await();
        (void)c.operator co_await();
    }, "CompletionCell awaited twice"));
}

TEST(closing_an_executor_on_its_own_thread) {
    CHECK(dies([] {
        sdk::SerialExecutor ex;
        (void)ex.start();
        (void)ex.post(sdk::Closure([&ex] { ex.close(); }));
        for (;;) pause();
    }, "SerialExecutor::close() on its own thread"));
}

// It would wait for its own thread.
TEST(destroying_a_bridge_inside_its_own_on_state) {
    CHECK(dies([] {
        std::shared_ptr<logos::host::detail::BridgeShared> bridge;
        logos::host::BridgeCallbacks callbacks;
        callbacks.on_state = [&](std::string_view, const logos::host::BindingState&) { bridge->end(); };
        std::vector<logos::host::detail::BindingSpec> bindings(1);
        bindings[0].request.schema_cbor = {0xa0};
        bridge = std::make_shared<logos::host::detail::BridgeShared>(std::move(bindings), std::move(callbacks),
                                                                     logos::host::BridgeOptions{});
        lease_mock::MockRc rc;
        rc.establish_code = LOGOS_ERR_NOT_READY;  // the first look tells `Failing`
        logos_module_init_input_t in{};
        in.runtime_control = &rc.binding;
        const auto core = std::make_shared<sdk::detail::InstanceCore>(in, false);
        (void)bridge->begin(sdk::Services(core.get()));
        for (;;) pause();
    }, "a bridge was destroyed, or its module stopped, inside its own on_state"));
}

TEST(destroying_a_bridge_inside_a_job_of_its_own_worker) {
    CHECK(dies([] {
        auto bridge = std::make_shared<logos::host::detail::BridgeShared>(
            std::vector<logos::host::detail::BindingSpec>{}, logos::host::BridgeCallbacks{}, logos::host::BridgeOptions{});
        lease_mock::MockRc rc;
        logos_module_init_input_t in{};
        in.runtime_control = &rc.binding;
        const auto core = std::make_shared<sdk::detail::InstanceCore>(in, false);
        (void)bridge->begin(sdk::Services(core.get()));
        (void)bridge->on_worker([&] { bridge->end(); });
        for (;;) pause();
    }, "a bridge was destroyed inside a job of its own worker"));
}

#endif
