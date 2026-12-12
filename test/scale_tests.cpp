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
// The last phase is the one that shows what a cache is for: traffic in which
// each distinct input arrives `reuse` times, so one lookup in `reuse` walks the
// pipeline and the rest are hits. The same traffic is then replayed with the
// cache switched off, and the two totals are compared.
//
//   usage: scale_tests [functions] [calls_per_function] [rules] [reuse]
//   default: 10000 functions, 10 calls each, 10000 rules, reuse 10
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "cache.h"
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
    // How many times each distinct input arrives. 10 means one miss and nine
    // hits per input, once the cache is warm.
    const std::size_t kReuse =
        argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 10;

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

    // --- phase 6: the cache ------------------------------------------------
    // The same wide table as phase 4, now behind the path cache. A cold lookup
    // pays the full scan; a warm one is a hash lookup. Both must return the
    // same answer, which is checked.
    const std::size_t kWarm = kRules < 10000 ? kRules : 10000;
    ft::Datapath dp(&fns, &pipeline, kWarm == 0 ? 1 : kWarm);

    std::size_t cache_wrong = 0;
    const auto cold_start = Clock::now();
    for (std::size_t i = 0; i < kWarm; ++i) {
        const ft::Datapath::Lookup r = dp.Run(i);
        if (!r.walk.ok() || r.from_cache || r.walk.output != static_cast<std::uint64_t>(i) * 2) {
            ++cache_wrong;
        }
        sink += r.walk.output;
    }
    const double cold_ms = MillisSince(cold_start);

    const auto warm_start = Clock::now();
    for (std::size_t i = 0; i < kWarm; ++i) {
        const ft::Datapath::Lookup r = dp.Run(i);
        if (!r.from_cache || r.walk.output != static_cast<std::uint64_t>(i) * 2) {
            ++cache_wrong;
        }
        sink += r.walk.output;
    }
    const double warm_ms = MillisSince(warm_start);

    failures += Failures(cache_wrong == 0, "every cached lookup matched the full walk");
    failures += Failures(dp.cache().stats().hits == kWarm, "the second pass was all hits");
    failures += Failures(dp.cache().stats().evictions == 0, "nothing was evicted");

    // Revalidation: one rule change, with kWarm entries cached that all went
    // through the table that changed.
    ft::Rule poke;
    poke.priority = 100000;  // above every rule phase 4 installed
    poke.match = 0;
    poke.mask = ~std::uint64_t{0};  // claims input 0 only
    poke.cookie = twice;
    poke.action = ft::Action::Output;
    ft::RevalidationReport reval;
    dp.AddRule(0, poke, &reval);
    failures += Failures(reval.checked == kWarm, "the sweep checked every entry");
    failures += Failures(reval.repaired == 0, "an identical answer is not a repair");

    // --- phase 7: traffic with reuse ---------------------------------------
    // kWarm distinct inputs, each arriving kReuse times, interleaved so the
    // traffic looks like a stream rather than a sorted sweep. With the cache on
    // the first arrival of each input walks and the rest are hits; with it off
    // every arrival walks. Same traffic, same checks, both ways.
    const std::size_t kTraffic = kWarm * kReuse;
    std::size_t traffic_wrong = 0;

    dp.cache().Clear();
    dp.cache().ResetStats();
    dp.SetCaching(true);
    dp.SetPolicy(ft::RevalidationPolicy::Manual);  // no rules change here

    const auto cached_start = Clock::now();
    for (std::size_t round = 0; round < kReuse; ++round) {
        for (std::size_t i = 0; i < kWarm; ++i) {
            const ft::Datapath::Lookup r = dp.Run(i);
            if (!r.walk.ok() || r.walk.output != static_cast<std::uint64_t>(i) * 2) {
                ++traffic_wrong;
            }
            sink += r.walk.output;
        }
    }
    const double cached_ms = MillisSince(cached_start);
    const ft::CacheStats traffic_stats = dp.cache().stats();

    dp.SetCaching(false);  // also clears the cache
    const auto uncached_start = Clock::now();
    for (std::size_t round = 0; round < kReuse; ++round) {
        for (std::size_t i = 0; i < kWarm; ++i) {
            const ft::Datapath::Lookup r = dp.Run(i);
            if (!r.walk.ok() || r.from_cache ||
                r.walk.output != static_cast<std::uint64_t>(i) * 2) {
                ++traffic_wrong;
            }
            sink += r.walk.output;
        }
    }
    const double uncached_ms = MillisSince(uncached_start);

    failures += Failures(traffic_wrong == 0, "every lookup in the traffic was correct");
    failures += Failures(traffic_stats.misses == kWarm,
                         "each distinct input missed exactly once");
    failures += Failures(traffic_stats.hits == kTraffic - kWarm,
                         "every other arrival was a hit");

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
    const double ns_cold = kWarm == 0 ? 0.0 : cold_ms * 1e6 / static_cast<double>(kWarm);
    const double ns_warm = kWarm == 0 ? 0.0 : warm_ms * 1e6 / static_cast<double>(kWarm);
    std::printf("\ncache: %zu lookups over a table of %zu rules\n", kWarm, kRules);
    std::printf("  cold    %10.3f ms   (%8.1f ns per lookup, full walk)\n",
                cold_ms, ns_cold);
    std::printf("  warm    %10.3f ms   (%8.1f ns per lookup, cache hit)\n",
                warm_ms, ns_warm);
    std::printf("  speedup %10.1fx\n", ns_warm == 0.0 ? 0.0 : ns_cold / ns_warm);
    std::printf("  revalidate %7.3f ms   (%8.1f ns per entry, %llu checked)\n",
                reval.millis,
                reval.checked == 0 ? 0.0
                                   : reval.millis * 1e6 / static_cast<double>(reval.checked),
                static_cast<unsigned long long>(reval.checked));

    const double ns_cached = kTraffic == 0 ? 0.0
                           : cached_ms * 1e6 / static_cast<double>(kTraffic);
    const double ns_uncached = kTraffic == 0 ? 0.0
                             : uncached_ms * 1e6 / static_cast<double>(kTraffic);
    std::printf("\ntraffic: %zu lookups, %zu distinct inputs seen %zu times each,"
                " table of %zu rules\n", kTraffic, kWarm, kReuse, kRules);
    std::printf("  cache on  %10.3f ms   (%8.1f ns per lookup, %llu misses, "
                "%llu hits, %.1f%% hit rate)\n",
                cached_ms, ns_cached,
                static_cast<unsigned long long>(traffic_stats.misses),
                static_cast<unsigned long long>(traffic_stats.hits),
                traffic_stats.hit_rate() * 100.0);
    std::printf("  cache off %10.3f ms   (%8.1f ns per lookup, every one a full walk)\n",
                uncached_ms, ns_uncached);
    std::printf("  speedup   %10.1fx\n",
                cached_ms == 0.0 ? 0.0 : uncached_ms / cached_ms);

    std::printf("\n  checksum %llu\n", static_cast<unsigned long long>(sink));

    if (failures == 0) {
        std::printf("\nPASS\n");
        return 0;
    }
    std::printf("\n%d check(s) FAILED\n", failures);
    return 1;
}
