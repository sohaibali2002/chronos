// tests/harness.hpp
// ==================
//
// A 150-line test harness instead of a dependency.
//
// Rationale: the core library is dependency-free on purpose, so a trading system
// can link it without inheriting a runtime. Tests are the one place a dependency
// would be harmless, but vendoring GoogleTest (or fetching it at configure time)
// makes CI slower and the build non-hermetic for no gain at this scale. This
// harness gives registration, assertions with file/line context, and a runner
// that returns non-zero on failure -- everything CTest needs.
//
// Assertion policy: `CHECK_*` records a failure and continues (so one test can
// report several problems), `REQUIRE_*` aborts the test by throwing (so a null
// dereference does not follow a failed precondition).

#pragma once

#include <cmath>
#include <cstdio>
#include <exception>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>

#include "chronos/core/result.hpp"

namespace chronos {
// Test-only streaming of Status so CHECK_EQ can print it.
inline std::ostream& operator<<(std::ostream& stream, Status status) {
    return stream << to_string(status);
}
}  // namespace chronos

namespace chronos_test {

struct TestCase {
    const char* name;
    void (*function)();
};

std::vector<TestCase>& registry();

struct Registrar {
    Registrar(const char* name, void (*function)());
};

class Failure : public std::exception {
public:
    explicit Failure(std::string message) : message_(std::move(message)) {}
    [[nodiscard]] const char* what() const noexcept override { return message_.c_str(); }

private:
    std::string message_;
};

/// Per-test failure counter, reset by the runner.
int& current_failures();

/// Render a value for a failure message, or a placeholder when the type has no
/// stream operator (vectors, intervals, ...). Keeps CHECK_EQ usable everywhere.
template <class T>
std::string show(const T& value) {
    if constexpr (requires(std::ostream& os, const T& v) { os << v; }) {
        std::ostringstream stream;
        stream << value;
        return stream.str();
    } else {
        return "<value>";
    }
}

inline void report_failure(const char* file, int line, const std::string& message) {
    ++current_failures();
    std::fprintf(stderr, "    %s:%d: %s\n", file, line, message.c_str());
}

int run_all(int argc, char** argv);

}  // namespace chronos_test

#define CT_CONCAT_(a, b) a##b
#define CT_CONCAT(a, b) CT_CONCAT_(a, b)

#define TEST(name)                                                            \
    static void name();                                                       \
    static ::chronos_test::Registrar CT_CONCAT(reg_, name)(#name, &name);     \
    static void name()

#define CHECK(condition)                                                      \
    do {                                                                      \
        if (!(condition)) {                                                   \
            ::chronos_test::report_failure(__FILE__, __LINE__,                \
                                           "CHECK failed: " #condition);      \
        }                                                                     \
    } while (false)

#define CHECK_EQ(actual, expected)                                            \
    do {                                                                      \
        const auto ct_a = (actual);                                           \
        const auto ct_e = (expected);                                         \
        if (!(ct_a == ct_e)) {                                                \
            std::ostringstream ct_out;                                        \
            ct_out << "CHECK_EQ failed: " #actual " == " #expected            \
                   << " (left=" << ::chronos_test::show(ct_a)                 \
                   << ", right=" << ::chronos_test::show(ct_e) << ")";        \
            ::chronos_test::report_failure(__FILE__, __LINE__, ct_out.str()); \
        }                                                                     \
    } while (false)

#define CHECK_NE(actual, unexpected)                                          \
    do {                                                                      \
        if ((actual) == (unexpected)) {                                       \
            ::chronos_test::report_failure(__FILE__, __LINE__,                \
                                           "CHECK_NE failed: " #actual);      \
        }                                                                     \
    } while (false)

#define CHECK_NEAR(actual, expected, tolerance)                               \
    do {                                                                      \
        const double ct_diff = std::fabs(static_cast<double>(actual) -        \
                                         static_cast<double>(expected));      \
        if (ct_diff > static_cast<double>(tolerance)) {                       \
            std::ostringstream ct_out;                                        \
            ct_out << "CHECK_NEAR failed: " #actual " = " << (actual)         \
                   << ", expected " << (expected) << " +/- " << (tolerance);  \
            ::chronos_test::report_failure(__FILE__, __LINE__, ct_out.str()); \
        }                                                                     \
    } while (false)

#define REQUIRE(condition)                                                    \
    do {                                                                      \
        if (!(condition)) {                                                   \
            std::ostringstream ct_out;                                        \
            ct_out << "REQUIRE failed: " #condition;                          \
            ::chronos_test::report_failure(__FILE__, __LINE__, ct_out.str()); \
            throw ::chronos_test::Failure(ct_out.str());                      \
        }                                                                     \
    } while (false)

#define REQUIRE_EQ(actual, expected)                                          \
    do {                                                                      \
        if (!((actual) == (expected))) {                                      \
            std::ostringstream ct_out;                                        \
            ct_out << "REQUIRE_EQ failed: " #actual " == " #expected;         \
            ::chronos_test::report_failure(__FILE__, __LINE__, ct_out.str()); \
            throw ::chronos_test::Failure(ct_out.str());                      \
        }                                                                     \
    } while (false)

#define REQUIRE_TRUE(expression)                                              \
    do {                                                                      \
        const auto& ct_value = (expression);                                  \
        if (!static_cast<bool>(ct_value)) {                                   \
            std::ostringstream ct_out;                                        \
            ct_out << "REQUIRE_TRUE failed; error="                           \
                   << ::chronos::to_string(ct_value.error().code) << " ("     \
                   << ct_value.error().detail << ")";                         \
            ::chronos_test::report_failure(__FILE__, __LINE__, ct_out.str()); \
            throw ::chronos_test::Failure(ct_out.str());                      \
        }                                                                     \
    } while (false)
