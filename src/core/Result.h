#pragma once

#include <string>
#include <utility>
#include <variant>

namespace ps5v {

// Minimal value-or-error type (std::expected is C++23; the project targets C++20).
template <typename T>
class Result {
public:
    static Result ok(T value) { return Result(std::in_place_index<0>, std::move(value)); }
    static Result fail(std::string error) { return Result(std::in_place_index<1>, std::move(error)); }

    [[nodiscard]] bool isOk() const { return data_.index() == 0; }
    explicit operator bool() const { return isOk(); }

    T& value() & { return std::get<0>(data_); }
    const T& value() const& { return std::get<0>(data_); }
    T&& value() && { return std::get<0>(std::move(data_)); }

    [[nodiscard]] const std::string& error() const { return std::get<1>(data_); }

private:
    template <std::size_t I, typename U>
    Result(std::in_place_index_t<I> idx, U&& v) : data_(idx, std::forward<U>(v)) {}

    std::variant<T, std::string> data_;
};

}  // namespace ps5v
