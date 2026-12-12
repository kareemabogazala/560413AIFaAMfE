// Scale test: fill the table with many functions, then call every one of them
// several times, and time both phases.
//
// It also checks the outputs, so a run that is fast because it stopped doing
// the work cannot pass. Every call's result is compared against the kind's
// definition computed directly.
//
// It then does the same for the pipeline: how lookup cost grows with the
// number of rules in a table, and what a deep chain of tables costs per walk.
//
//   usage: scale_tests [functions] [calls_per_function] [rules]
//   default: 10000 functions, 10 calls each -> 100000 calls, 10000 rules
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "function_table.h"
#include "pipeline.h"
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
    const std::size_t kRules =
        argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 10000;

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

    // --- phase 4: pipeline lookup -----------------------------------------
    // One table, kRules rules, each an exact match on a distinct value. Lookup
    // is a scan in priority order, so this measures how a walk slows down as a
    // table fills up. Every rule runs the same doubling function, so the
    // expected output of a walk on input i is 2 * i.
    const ft::Registry registry2 = ft::BuiltinRegistry();
    ft::FunctionTable fns;
    ft::Pipeline pipeline;

    ft::FunctionSpec twice_spec;
    twice_spec.kind = "scale";
    twice_spec.name = "twice";
    twice_spec.params.Set("factor", "2");
    std::string err;
    const ft::Cookie twice = registry2.Instantiate(twice_spec, &fns, &err);
    failures += Failures(twice != ft::kNoCookie, "add the walk function");

    const auto rules_start = Clock::now();
    for (std::size_t i = 0; i < kRules; ++i) {
        ft::Rule r;
        r.priority = static_cast<std::uint32_t>(i % 1000);
        r.match = i;
        r.mask = ~std::uint64_t{0};  // exact match
        r.cookie = twice;
        r.action = ft::Action::Output;
        pipeline.EnsureTable(0).AddRule(r);
    }
    const double rules_ms = MillisSince(rules_start);
    failures += Failures(pipeline.RuleCount() == kRules, "every rule was installed");

    std::size_t walk_ok = 0;
    std::size_t walk_wrong = 0;
    const auto walk_start = Clock::now();
    for (std::size_t i = 0; i < kRules; ++i) {
        const ft::Walk w = pipeline.Run(fns, i);
        if (!w.ok()) {
            ++walk_wrong;
            continue;
        }
        if (w.output != static_cast<std::uint64_t>(i) * 2) ++walk_wrong;
        ++walk_ok;
        sink += w.output;
    }
    const double walk_ms = MillisSince(walk_start);
    failures += Failures(walk_ok == kRules, "every input found its rule");
    failures += Failures(walk_wrong == 0, "every walk returned the right output");

    // --- phase 5: pipeline depth ------------------------------------------
    // A chain of kMaxHops tables, each handing its result to the next, so one
    // walk pays for the full depth. identity keeps the arithmetic trivial: the
    // output must equal the input.
    ft::Pipeline chain;
    ft::FunctionSpec id_spec;
    id_spec.kind = "identity";
    id_spec.name = "passthrough";
    const ft::Cookie id = registry2.Instantiate(id_spec, &fns, &err);
    const std::size_t depth = ft::Pipeline::kMaxHops;
    for (std::size_t i = 0; i < depth; ++i) {
        ft::Rule r;
        r.match = 0;
        r.mask = 0;  // wildcard
        r.cookie = id;
        if (i + 1 < depth) {
            r.action = ft::Action::Goto;
            r.next_table = static_cast<ft::TableId>(i + 1);
        }
        chain.EnsureTable(static_cast<ft::TableId>(i)).AddRule(r);
    }

    const std::size_t kChainWalks = 100000;
    std::size_t chain_wrong = 0;
    const auto chain_start = Clock::now();
    for (std::size_t i = 0; i < kChainWalks; ++i) {
        const ft::Walk w = chain.Run(fns, i);
        if (!w.ok() || w.output != i || w.path.size() != depth) ++chain_wrong;
        sink += w.output;
    }
    const double chain_ms = MillisSince(chain_start);
    failures += Failures(chain_wrong == 0, "every deep walk returned its input");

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

    const double ns_per_walk = kRules == 0 ? 0.0
                             : walk_ms * 1e6 / static_cast<double>(kRules);
    const double ns_per_deep = chain_ms * 1e6 / static_cast<double>(kChainWalks);
    std::printf("\npipeline: %zu rules in one table, %zu walks\n", kRules, kRules);
    std::printf("  install %10.3f ms   (%8.1f ns per rule)\n", rules_ms,
                kRules == 0 ? 0.0 : rules_ms * 1e6 / static_cast<double>(kRules));
    std::printf("  walk    %10.3f ms   (%8.1f ns per walk, scan of up to %zu rules)\n",
                walk_ms, ns_per_walk, kRules);
    std::printf("\npipeline depth: %zu tables, %zu walks of %zu hops each\n",
                depth, kChainWalks, depth);
    std::printf("  walk    %10.3f ms   (%8.1f ns per walk, %6.1f ns per hop)\n",
                chain_ms, ns_per_deep, ns_per_deep / static_cast<double>(depth));
    std::printf("\n  checksum %llu\n", static_cast<unsigned long long>(sink));

    if (failures == 0) {
        std::printf("\nPASS\n");
        return 0;
    }
    std::printf("\n%d check(s) FAILED\n", failures);
    return 1;
}
