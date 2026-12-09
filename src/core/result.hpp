#pragma once

#include <concepts>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

static_assert(sizeof(void*) == 4, "med91-flasher must be built as 32-bit x86.");

namespace med9 {

enum class ErrorKind {
    DeviceOpen,
    Link,
    Timeout,
    Protocol,
    InvalidInput,
    Io,
    NoVoltage,
    VoltageReadFailed,
    NotArmed,
    Aborted,
    Internal,
};

[[nodiscard]] const char* error_kind_name(ErrorKind kind) noexcept;

struct Error {
    ErrorKind kind = ErrorKind::Internal;
    std::string message;

    [[nodiscard]] static Error make(ErrorKind k, std::string msg) {
        return Error{k, std::move(msg)};
    }
    [[nodiscard]] static Error device_open(std::string msg) {
        return Error{ErrorKind::DeviceOpen, std::move(msg)};
    }
    [[nodiscard]] static Error link(std::string msg) {
        return Error{ErrorKind::Link, std::move(msg)};
    }
    [[nodiscard]] static Error timeout(std::string msg) {
        return Error{ErrorKind::Timeout, std::move(msg)};
    }
    [[nodiscard]] static Error protocol(std::string msg) {
        return Error{ErrorKind::Protocol, std::move(msg)};
    }
    [[nodiscard]] static Error invalid_input(std::string msg) {
        return Error{ErrorKind::InvalidInput, std::move(msg)};
    }
    [[nodiscard]] static Error io(std::string msg) {
        return Error{ErrorKind::Io, std::move(msg)};
    }
    [[nodiscard]] static Error no_voltage(std::string msg) {
        return Error{ErrorKind::NoVoltage, std::move(msg)};
    }
    [[nodiscard]] static Error voltage_read_failed(std::string msg) {
        return Error{ErrorKind::VoltageReadFailed, std::move(msg)};
    }
    [[nodiscard]] static Error not_armed(std::string msg) {
        return Error{ErrorKind::NotArmed, std::move(msg)};
    }
    [[nodiscard]] static Error aborted(std::string msg) {
        return Error{ErrorKind::Aborted, std::move(msg)};
    }
    [[nodiscard]] static Error internal(std::string msg) {
        return Error{ErrorKind::Internal, std::move(msg)};
    }

    [[nodiscard]] friend bool operator==(const Error&, const Error&) = default;
};

static_assert(std::is_nothrow_move_constructible_v<Error>, "Error must be nothrow move-constructible.");

struct Unit {
    [[nodiscard]] friend constexpr bool operator==(Unit, Unit) noexcept = default;
};

namespace detail {

[[noreturn]] void abort_on_result_error(const Error& err) noexcept;
[[noreturn]] void abort_on_result_ok() noexcept;

} // namespace detail

// Strict C++20 Result<T>:
// - Rejects Result<bool> (and Result<Error>) at compile time.
// - [[nodiscard]] + /we4834 prevents silently dropping a Result.
// - Named .ok() only (no operator bool, no operator*, no operator->).
// - .value() on an error prints one line to stderr and calls std::abort().
// - .value() && returns by value so temporaries cannot dangle.
template <class T>
    requires(!std::same_as<std::remove_cv_t<T>, bool> &&
             !std::same_as<std::remove_cv_t<T>, Error>)
class [[nodiscard]] Result {
public:
    Result(T value) noexcept(std::is_nothrow_move_constructible_v<T>)
        : storage_(std::move(value)) {}

    Result(Error error) noexcept
        : storage_(std::move(error)) {}

    Result(const Result&) = default;
    Result(Result&&) = default;
    ~Result() = default;

    // Never leave storage_ valueless_by_exception() when constructing T throws during assignment.
    Result& operator=(const Result& other)
        requires std::copy_constructible<T>
    {
        if (this == &other) {
            return *this;
        }
        if (other.ok()) {
            if constexpr (std::is_nothrow_move_constructible_v<T>) {
                T copy(std::get<T>(other.storage_));
                storage_.template emplace<T>(std::move(copy));
            } else {
                Error fallback = ok() ? Error{ErrorKind::Internal, {}}
                                      : std::move(std::get<Error>(storage_));
                try {
                    storage_.template emplace<T>(std::get<T>(other.storage_));
                } catch (...) {
                    if (storage_.valueless_by_exception()) {
                        storage_.template emplace<Error>(std::move(fallback));
                    }
                    throw;
                }
            }
        } else {
            Error err_copy = std::get<Error>(other.storage_);
            storage_.template emplace<Error>(std::move(err_copy));
        }
        return *this;
    }

    Result& operator=(Result&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
        requires std::move_constructible<T>
    {
        if (this == &other) {
            return *this;
        }
        if (other.ok()) {
            if constexpr (std::is_nothrow_move_constructible_v<T>) {
                storage_.template emplace<T>(std::move(std::get<T>(other.storage_)));
            } else {
                Error fallback = ok() ? Error{ErrorKind::Internal, {}}
                                      : std::move(std::get<Error>(storage_));
                try {
                    storage_.template emplace<T>(std::move(std::get<T>(other.storage_)));
                } catch (...) {
                    if (storage_.valueless_by_exception()) {
                        storage_.template emplace<Error>(std::move(fallback));
                    }
                    throw;
                }
            }
        } else {
            storage_.template emplace<Error>(std::move(std::get<Error>(other.storage_)));
        }
        return *this;
    }

    [[nodiscard]] bool ok() const noexcept {
        return std::holds_alternative<T>(storage_);
    }

    [[nodiscard]] T& value() & {
        if (!ok()) {
            detail::abort_on_result_error(std::get<Error>(storage_));
        }
        return std::get<T>(storage_);
    }

    [[nodiscard]] const T& value() const& {
        if (!ok()) {
            detail::abort_on_result_error(std::get<Error>(storage_));
        }
        return std::get<T>(storage_);
    }

    [[nodiscard]] T value() && {
        if (!ok()) {
            detail::abort_on_result_error(std::get<Error>(storage_));
        }
        return std::get<T>(std::move(storage_));
    }

    T value() const&& = delete;

    [[nodiscard]] Error& error() & {
        if (ok()) {
            detail::abort_on_result_ok();
        }
        return std::get<Error>(storage_);
    }

    [[nodiscard]] const Error& error() const& {
        if (ok()) {
            detail::abort_on_result_ok();
        }
        return std::get<Error>(storage_);
    }

    [[nodiscard]] Error error() && {
        if (ok()) {
            detail::abort_on_result_ok();
        }
        return std::get<Error>(std::move(storage_));
    }

    Error error() const&& = delete;

private:
    std::variant<T, Error> storage_;
};

using Done = Result<Unit>;

[[nodiscard]] inline Done ok() noexcept {
    return Done{Unit{}};
}

} // namespace med9

#define MED9_CONCAT_IMPL(a, b) a##b
#define MED9_CONCAT(a, b) MED9_CONCAT_IMPL(a, b)

#define MED9_TRY(var, expr)                                                       \
    auto MED9_CONCAT(med9_try_res_, __LINE__) = (expr);                           \
    if (!MED9_CONCAT(med9_try_res_, __LINE__).ok()) {                             \
        return std::move(MED9_CONCAT(med9_try_res_, __LINE__)).error();           \
    }                                                                             \
    auto var = std::move(MED9_CONCAT(med9_try_res_, __LINE__)).value()

#define MED9_TRY_DONE(expr)                                                       \
    do {                                                                          \
        auto MED9_CONCAT(med9_try_done_, __LINE__) = (expr);                      \
        if (!MED9_CONCAT(med9_try_done_, __LINE__).ok()) {                        \
            return std::move(MED9_CONCAT(med9_try_done_, __LINE__)).error();      \
        }                                                                         \
    } while (false)
