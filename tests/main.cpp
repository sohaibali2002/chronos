// tests/main.cpp -- harness implementation and test runner.

#include "harness.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace chronos_test {

std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

Registrar::Registrar(const char* name, void (*function)()) {
    registry().push_back(TestCase{name, function});
}

int& current_failures() {
    static int failures = 0;
    return failures;
}

int run_all(int argc, char** argv) {
    std::vector<TestCase> cases = registry();
    std::sort(cases.begin(), cases.end(),
              [](const TestCase& a, const TestCase& b) { return std::strcmp(a.name, b.name) < 0; });

    const char* filter = argc > 1 ? argv[1] : nullptr;
    int failed_tests = 0;
    int total_failures = 0;
    int ran = 0;

    const auto start = std::chrono::steady_clock::now();
    for (const TestCase& test : cases) {
        if (filter != nullptr && std::strstr(test.name, filter) == nullptr) continue;
        ++ran;
        current_failures() = 0;
        std::printf("[ RUN  ] %s\n", test.name);
        try {
            test.function();
        } catch (const Failure&) {
            // failure already recorded
        } catch (const std::exception& error) {
            report_failure(test.name, 0, std::string("uncaught exception: ") + error.what());
        } catch (...) {
            report_failure(test.name, 0, "uncaught non-standard exception");
        }
        if (current_failures() == 0) {
            std::printf("[  OK  ] %s\n", test.name);
        } else {
            std::printf("[ FAIL ] %s (%d failure(s))\n", test.name, current_failures());
            failed_tests += 1;
        }
        total_failures += current_failures();
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();
    std::printf("\n%ssummary: %d test(s) run, %d failed, %d assertion failure(s), %lld ms\n",
                failed_tests == 0 ? "" : "FAILED: ", ran, failed_tests, total_failures,
                static_cast<long long>(elapsed));
    if (ran == 0) {
        std::printf("no tests matched the filter\n");
        return 2;
    }
    return failed_tests == 0 ? 0 : 1;
}

}  // namespace chronos_test

int main(int argc, char** argv) { return chronos_test::run_all(argc, argv); }
