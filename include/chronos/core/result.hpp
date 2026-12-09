// core/result.hpp
// ===============
//
// A value-or-error type and the framework's status vocabulary.
//
// Why not `std::expected`? The project baseline is C++20 (gcc 12 on Debian
// bookworm, clang 15, MSVC 19.3x). `std::expected` is a C++23 library feature
// and its availability varies between standard-library versions of otherwise
// identical compilers, so a `chronos::Result<T>` keeps the build reproducible
// on every toolchain CI supports. The API is deliberately shaped like
// `std::expected` so that a future migration is mechanical.
//
// Error policy, stated once here and assumed everywhere else:
//
//   * Errors crossing an API boundary are *values*, returned by the function.
//     Exceptions are never used for control flow inside CHRONOS.
//   * Nothing in the capture or replay hot path throws; allocation failures and
//     malformed input surface as `Status` codes.
//   * `Error::detail` is a short, static-lifetime English phrase suitable for a
//     log line. Human-facing explanation belongs in doc/, not in the error.

#pragma once

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "chronos/core/types.hpp"

namespace chronos {

/// The complete set of failure modes the framework distinguishes.
///
/// The CLI maps these onto process exit codes (doc/reference/exit-codes.md);
/// adding a status is a user-visible change and needs a changelog entry.
enum class Status : std::uint16_t {
    ok = 0,                ///< Success; only appears as the implicit "no error".
    invalid_argument,      ///< Caller passed something structurally impossible.
    out_of_range,          ///< A value parsed but violates a documented bound.
    not_found,             ///< Lookup missed (event, stream, calibration).
    duplicate,             ///< An object that must be unique already exists.
    corrupt_data,          ///< Checksum, magic, length or schema mismatch.
    io_error,              ///< Filesystem or stream failure; the OS said no.
    unsupported,           ///< Well-formed input the build cannot handle.
    cycle_detected,        ///< Causal edges form a cycle: inconsistent evidence.
    contract_violation,    ///< A temporal contract failed during verification.
    indeterminate,         ///< Evidence is insufficient to decide either way.
    buffer_full,           ///< A bounded queue refused an item (loss is explicit).
    conflict,              ///< Two facts contradict each other (e.g. double ack).
    internal,              ///< A bug in CHRONOS; report it.
};

/// Stable lowercase spelling of a status, used in reports and JSON output.
[[nodiscard]] std::string_view to_string(Status status) noexcept;

/// Status plus a static, human-readable explanation.
///
/// `Error` is cheap to copy (one enum and one string) and is returned by value.
struct Error {
    Status code{Status::ok};
    std::string detail{};

    Error() noexcept = default;

    /// Implicit so that `return Status::io_error;` works in an `Error` function.
    Error(Status status) noexcept  // NOLINT(google-explicit-constructor)
        : code(status) {}

    Error(Status status, std::string_view message)
        : code(status), detail(message) {}

    [[nodiscard]] bool ok() const noexcept { return code == Status::ok; }
    explicit operator bool() const noexcept { return ok(); }
};

/// A value or an `Error`.
///
/// Invariant: exactly one of `value_` / `error_` is engaged, enforced by the
/// two implicit converting constructors and by `error()` on an engaged value
/// returning a synthesised `Status::internal` error rather than throwing.
template <class T>
class [[nodiscard]] Result {
    static_assert(!std::is_reference_v<T>, "Result<T&> is ambiguous; use Result<T*>");

public:
    using value_type = T;

    /// Implicit conversion from a value: `return 42;` in a `Result<int>` function.
    Result(T value)  // NOLINT(google-explicit-constructor)
        : value_(std::move(value)), engaged_(true) {}

    /// Implicit conversion from an error: `return Status::corrupt_data;`.
    Result(Error error)  // NOLINT(google-explicit-constructor)
        : error_(std::move(error)), engaged_(false) {}

    [[nodiscard]] bool has_value() const noexcept { return engaged_; }
    explicit operator bool() const noexcept { return engaged_; }

    /// Engaged value. Calling on an error returns a static default and is a bug;
    /// every call site in CHRONOS checks `has_value()` first.
    T& value() & {
        if (!engaged_) {
            static T fallback{};
            return fallback;
        }
        return value_;
    }
    const T& value() const& { return const_cast<Result*>(this)->value(); }
    T&& value() && { return std::move(value()); }

    T value_or(T fallback) const& { return engaged_ ? value_ : std::move(fallback); }

    [[nodiscard]] const Error& error() const noexcept {
        static const Error kNoError{Status::ok};
        static const Error kLogic{Status::internal, "Result::error() on an engaged value"};
        return engaged_ ? kLogic : error_;
    }

    [[nodiscard]] Status status() const noexcept { return engaged_ ? Status::ok : error_.code; }

private:
    T value_{};
    Error error_{};
    bool engaged_{false};
};

/// Convenience: a successful `Result<T>`.
template <class T>
[[nodiscard]] Result<T> ok(T value) {
    return Result<T>(std::move(value));
}

/// Convenience: an error `Result<T>`.
template <class T>
[[nodiscard]] Result<T> fail(Status status, std::string_view detail = {}) {
    return Result<T>(Error{status, detail});
}

/// Early-return propagation for `Result<T>`:
///
///     CHRONOS_TRY(auto header, read_header(reader));
///
/// On error the function returns `Result<U>` constructed from the `Error`, so
/// it only compiles inside a function returning a `Result`.
#define CHRONOS_DETAIL_CAT_(a, b) a##b
#define CHRONOS_DETAIL_CAT(a, b) CHRONOS_DETAIL_CAT_(a, b)

#define CHRONOS_TRY(var_decl, expr)                                              \
    auto CHRONOS_DETAIL_CAT(_chronos_try_, __LINE__) = (expr);                   \
    if (!CHRONOS_DETAIL_CAT(_chronos_try_, __LINE__).has_value()) {              \
        return CHRONOS_DETAIL_CAT(_chronos_try_, __LINE__).error();              \
    }                                                                            \
    var_decl = std::move(CHRONOS_DETAIL_CAT(_chronos_try_, __LINE__)).value()

}  // namespace chronos
