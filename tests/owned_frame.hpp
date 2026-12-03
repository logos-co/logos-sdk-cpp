// tests/owned_frame.hpp: a coroutine type of an author's own, whose owner destroys the frame.
#ifndef LOGOS_TESTS_OWNED_FRAME_HPP
#define LOGOS_TESTS_OWNED_FRAME_HPP

#include <coroutine>
#include <cstdlib>

struct OwnedFrame {
    struct promise_type {
        OwnedFrame get_return_object() noexcept {
            return OwnedFrame{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::abort(); }
    };
    explicit OwnedFrame(std::coroutine_handle<promise_type> handle) noexcept : h(handle) {}
    OwnedFrame(const OwnedFrame&) = delete;
    OwnedFrame& operator=(const OwnedFrame&) = delete;
    ~OwnedFrame() { h.destroy(); }
    std::coroutine_handle<promise_type> h;
};

#endif  // LOGOS_TESTS_OWNED_FRAME_HPP
