// logos/sdk/expected.hpp: errors as values [G616].
//
// `Expected<T, E>` holds a value or an error, as C++23's `std::expected` does; C++20 has none.
// `Result<T>` (failure.hpp) is `Expected<T, Failure>`. Reading the side an object does not hold is a
// broken precondition (G613): one line to standard error, then the process ends. Nothing here throws,
// so it behaves the same with exceptions off.
#ifndef LOGOS_SDK_EXPECTED_HPP
#define LOGOS_SDK_EXPECTED_HPP

#include "config.hpp"

#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

LOGOS_SDK_BEGIN

template <class E>
struct Unexpected {
    E error;
};

template <class E>
Unexpected<std::decay_t<E>> unexpected(E&& e) {
    return Unexpected<std::decay_t<E>>{std::forward<E>(e)};
}

template <class T, class E>
class [[nodiscard]] Expected {
    static_assert(!std::is_reference_v<T> && !std::is_reference_v<E>);

public:
    using value_type = T;
    using error_type = E;

    template <class U = T>
        requires std::is_default_constructible_v<U>
    Expected() : v_(std::in_place_index<0>) {}

    Expected(T value) : v_(std::in_place_index<0>, std::move(value)) {}

    template <class G>
        requires std::is_constructible_v<E, G&&>
    Expected(Unexpected<G> u) : v_(std::in_place_index<1>, std::move(u.error)) {}

    bool has_value() const noexcept { return v_.index() == 0; }
    explicit operator bool() const noexcept { return has_value(); }

    T& value() & {
        LOGOS_SDK_REQUIRE(has_value(), "Expected::value() on an error");
        return *std::get_if<0>(&v_);
    }
    const T& value() const& {
        LOGOS_SDK_REQUIRE(has_value(), "Expected::value() on an error");
        return *std::get_if<0>(&v_);
    }
    T&& value() && {
        LOGOS_SDK_REQUIRE(has_value(), "Expected::value() on an error");
        return std::move(*std::get_if<0>(&v_));
    }

    E& error() & {
        LOGOS_SDK_REQUIRE(!has_value(), "Expected::error() on a value");
        return *std::get_if<1>(&v_);
    }
    const E& error() const& {
        LOGOS_SDK_REQUIRE(!has_value(), "Expected::error() on a value");
        return *std::get_if<1>(&v_);
    }
    E&& error() && {
        LOGOS_SDK_REQUIRE(!has_value(), "Expected::error() on a value");
        return std::move(*std::get_if<1>(&v_));
    }

    T& operator*() & { return value(); }
    const T& operator*() const& { return value(); }
    T&& operator*() && { return std::move(*this).value(); }
    T* operator->() { return &value(); }
    const T* operator->() const { return &value(); }

private:
    std::variant<T, E> v_;
};

template <class E>
class [[nodiscard]] Expected<void, E> {
public:
    using value_type = void;
    using error_type = E;

    Expected() = default;

    template <class G>
        requires std::is_constructible_v<E, G&&>
    Expected(Unexpected<G> u) : e_(std::in_place, std::move(u.error)) {}

    bool has_value() const noexcept { return !e_.has_value(); }
    explicit operator bool() const noexcept { return has_value(); }

    void value() const { LOGOS_SDK_REQUIRE(has_value(), "Expected::value() on an error"); }

    E& error() & {
        LOGOS_SDK_REQUIRE(!has_value(), "Expected::error() on a value");
        return *e_;
    }
    const E& error() const& {
        LOGOS_SDK_REQUIRE(!has_value(), "Expected::error() on a value");
        return *e_;
    }
    E&& error() && {
        LOGOS_SDK_REQUIRE(!has_value(), "Expected::error() on a value");
        return std::move(*e_);
    }

private:
    std::optional<E> e_;
};

LOGOS_SDK_END

#endif  // LOGOS_SDK_EXPECTED_HPP
