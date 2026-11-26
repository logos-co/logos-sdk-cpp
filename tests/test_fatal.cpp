// Broken preconditions end the process (G613): one line to standard error, then abort. Each case runs
// in a forked child; the parent checks the child died of SIGABRT and wrote the fatal line.
#include <logos/sdk/executor.hpp>
#include <logos/sdk/expected.hpp>
#include <logos/sdk/failure.hpp>
#include <logos/sdk/owner.hpp>
#include <logos/sdk/resume.hpp>

#include "check.hpp"

#if defined(__unix__) || defined(__APPLE__)

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace sdk = logos::sdk;

namespace {

void no_release(void*) {}

// Runs `body` in a child; true when the child aborted after writing "logos-sdk-cpp: fatal: <what>".
template <class F>
bool dies(F body, const char* what) {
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
    const bool aborted = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
    const bool said = err.find(std::string("logos-sdk-cpp: fatal: ") + what) != std::string::npos;
    if (!aborted || !said) std::printf("     child status %d, stderr: %s\n", status, err.c_str());
    return aborted && said;
}

}  // namespace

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

#endif
