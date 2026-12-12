// Scale test: fill the table with many functions, then call every one of them
// several times, and time both phases.
//
// It also checks the outputs, so a run that is fast because it stopped doing
// the work cannot pass. Every call's result is compared against the kind's
// definition computed directly.
//
//   usage: scale_tests [functions] [calls_per_function]
//   default: 10000 functions, 10 calls each -> 100000 calls
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "function_table.h"
#include "registry.h"

namespace {

using Clock = std::chrono::steady_clock;

double MillisSince(Clock::time_point start) {
    const auto elapsed = Clock::now() - start;
    return std::chrono::duration<double, std::milli>(elapsed).count();
}

int Failures(bool condition, const char* what) {
    if (condition) return 0;
    std::printf("FAIL %s\n", what);
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    const std::size_t kFunctions =
        argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 10000;
    const std::size_t kCallsEach =
        argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 10;

    const ft::Registry registry = ft::BuiltinRegistry();
    ft::FunctionTable table;
    std::vector<ft::Cookie> cookies;
    cookies.reserve(kFunctions);

    int failures = 0;

    // --- phase 1: add ------------------------------------------------------
    // Every function is 'scale' with its own factor, so entry i is a distinct
    // function and the expected output of each call is known: x * (i + 1).
    const auto add_start = Clock::now();
    for (std::size_t i = 0; i < kFunctions; ++i) {
        ft::FunctionSpec spec;
        spec.kind = "scale";
        spec.name = "scale_" + std::to_string(i);
        spec.params.Set("factor", std::to_string(i + 1));

        std::string error;
        const ft::Cookie c = registry.Instantiate(spec, &table, &error);
        if (c == ft::kNoCookie) {
            std::printf("FAIL add %zu: %s\n", i, error.c_str());
            ++failures;
            break;
        }
        cookies.push_back(c);
    }
    const double add_ms = MillisSince(add_start);

    failures += Failures(table.Size() == kFunctions, "table holds every function");
    failures += Failures(cookies.size() == kFunctions, "every add returned a cookie");

    // --- phase 2: run ------------------------------------------------------
    std::size_t ok_calls = 0;
    std::size_t wrong = 0;
    std::uint64_t sink = 0;  // keeps the optimiser from dropping the calls

    const auto run_start = Clock::now();
    for (std::size_t i = 0; i < cookies.size(); ++i) {
        const std::uint64_t factor = static_cast<std::uint64_t>(i) + 1;
        for (std::size_t k = 0; k < kCallsEach; ++k) {
            const std::uint64_t x = static_cast<std::uint64_t>(k);
            const ft::Result r = table.Run(cookies[i], x);
            if (!r.ok()) {
                ++wrong;
            } else {
                if (r.output != x * factor) ++wrong;
                ++ok_calls;
                sink += r.output;
            }
        }
    }
    const double run_ms = MillisSince(run_start);

    const std::size_t expected_calls = cookies.size() * kCallsEach;
    failures += Failures(ok_calls == expected_calls, "every call returned Ok");
    failures += Failures(wrong == 0, "every call returned the right output");

    // --- phase 3: delete ---------------------------------------------------
    const auto del_start = Clock::now();
    for (ft::Cookie c : cookies) {
        if (!table.Remove(c)) ++failures;
    }
    const double del_ms = MillisSince(del_start);

    failures += Failures(table.Size() == 0, "table is empty after deleting all");

    // --- report ------------------------------------------------------------
    const double ns_per_call = expected_calls == 0 ? 0.0
                             : run_ms * 1e6 / static_cast<double>(expected_calls);
    const double ns_per_add = kFunctions == 0 ? 0.0
                            : add_ms * 1e6 / static_cast<double>(kFunctions);

    std::printf("\nscale test: %zu functions x %zu calls = %zu calls\n",
                kFunctions, kCallsEach, expected_calls);
    std::printf("  add     %10.3f ms   (%8.1f ns per add)\n", add_ms, ns_per_add);
    std::printf("  run     %10.3f ms   (%8.1f ns per call)\n", run_ms, ns_per_call);
    std::printf("  delete  %10.3f ms\n", del_ms);
    std::printf("  checksum %llu\n", static_cast<unsigned long long>(sink));

    if (failures == 0) {
        std::printf("\nPASS\n");
        return 0;
    }
    std::printf("\n%d check(s) FAILED\n", failures);
    return 1;
}
