// Tests for the path cache and the revalidator.
//
// The cases that matter: a hit returns exactly what a full walk returns, the
// cache stays inside its capacity, and a rule change that makes a cached answer
// wrong is caught by revalidation rather than served.
#include <cstdint>
#include <cstdio>
#include <string>

#include "cache.h"
#include "function_table.h"
#include "pipeline.h"
#include "registry.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool condition, const std::string& what) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("FAIL %s\n", what.c_str());
    }
}

void CheckEq(std::uint64_t got, std::uint64_t want, const std::string& what) {
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s: got %llu, want %llu\n", what.c_str(),
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

// A world to test against: a function table, a pipeline, and a datapath.
struct World {
    ft::Registry registry = ft::BuiltinRegistry();
    ft::FunctionTable functions;
    ft::Pipeline pipeline;

    ft::Cookie Add(const std::string& kind, const std::string& key,
                   const std::string& value, const std::string& name) {
        ft::FunctionSpec spec;
        spec.kind = kind;
        spec.name = name;
        if (!key.empty()) spec.params.Set(key, value);
        std::string error;
        const ft::Cookie c = registry.Instantiate(spec, &functions, &error);
        Check(c != ft::kNoCookie, "add function " + name + ": " + error);
        return c;
    }
};

ft::Rule OutputRule(std::uint32_t prio, std::uint64_t match, std::uint64_t mask,
                    ft::Cookie cookie) {
    ft::Rule r;
    r.priority = prio;
    r.match = match;
    r.mask = mask;
    r.cookie = cookie;
    r.action = ft::Action::Output;
    return r;
}

ft::Rule GotoRule(std::uint32_t prio, std::uint64_t match, std::uint64_t mask,
                  ft::Cookie cookie, ft::TableId next) {
    ft::Rule r = OutputRule(prio, match, mask, cookie);
    r.action = ft::Action::Goto;
    r.next_table = next;
    return r;
}

// --- the cases --------------------------------------------------------------

void TestHitMatchesWalk() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    w.pipeline.AddRule(0, OutputRule(0, 0, 0, twice));  // wildcard

    ft::Datapath dp(&w.functions, &w.pipeline);

    const ft::Datapath::Lookup first = dp.Run(21);
    Check(!first.from_cache, "the first lookup is a miss");
    Check(first.walk.ok(), "the first lookup succeeds");
    CheckEq(first.walk.output, 42, "the first lookup computes the answer");
    Check(first.walk.path.size() == 1, "the miss walked the pipeline");

    const ft::Datapath::Lookup second = dp.Run(21);
    Check(second.from_cache, "the second lookup is a hit");
    CheckEq(second.walk.output, first.walk.output, "a hit returns the same output");
    Check(second.walk.path.empty(), "a hit does not walk, so it records no hops");

    CheckEq(dp.cache().stats().hits, 1, "one hit");
    CheckEq(dp.cache().stats().misses, 1, "one miss");
    CheckEq(dp.cache().Size(), 1, "one entry cached");

    // A different input is a different question.
    const ft::Datapath::Lookup other = dp.Run(50);
    Check(!other.from_cache, "a new input misses");
    CheckEq(other.walk.output, 100, "a new input is computed");
    CheckEq(dp.cache().Size(), 2, "two entries cached");

    // Caching off: every lookup walks, and the cache is dropped.
    dp.SetCaching(false);
    const ft::Datapath::Lookup uncached = dp.Run(21);
    Check(!uncached.from_cache, "with caching off a repeat still walks");
    CheckEq(uncached.walk.output, 42, "the uncached answer is the same");
    CheckEq(dp.cache().Size(), 0, "turning caching off clears the cache");
}

void TestStartTableIsPartOfTheKey() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie plus1 = w.Add("offset", "delta", "1", "plus1");
    w.pipeline.AddRule(0, OutputRule(0, 0, 0, twice));
    w.pipeline.AddRule(1, OutputRule(0, 0, 0, plus1));

    ft::Datapath dp(&w.functions, &w.pipeline);
    CheckEq(dp.Run(10, 0).walk.output, 20, "input 10 from table 0");
    const ft::Datapath::Lookup from1 = dp.Run(10, 1);
    Check(!from1.from_cache, "the same input from another table is not a hit");
    CheckEq(from1.walk.output, 11, "input 10 from table 1");
    CheckEq(dp.cache().Size(), 2, "both starts are cached separately");
}

void TestOnlySuccessfulWalksAreCached() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    w.pipeline.AddRule(0, OutputRule(10, 4, 0xFF, twice));  // matches 4 only

    ft::Datapath dp(&w.functions, &w.pipeline);
    Check(!dp.Run(5).walk.ok(), "an unmatched input fails");
    CheckEq(dp.cache().Size(), 0, "a table miss is not cached");

    // Once a rule covers it, the answer appears: a cached miss would have
    // hidden this.
    dp.AddRule(0, OutputRule(0, 0, 0, twice));
    const ft::Datapath::Lookup now = dp.Run(5);
    Check(now.walk.ok(), "the new wildcard rule answers it");
    CheckEq(now.walk.output, 10, "and computes the right answer");
}

void TestEvictionIsLeastRecentlyUsed() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    w.pipeline.AddRule(0, OutputRule(0, 0, 0, twice));

    ft::Datapath dp(&w.functions, &w.pipeline, 3);
    CheckEq(dp.cache().capacity(), 3, "capacity is three");

    dp.Run(1);
    dp.Run(2);
    dp.Run(3);
    CheckEq(dp.cache().Size(), 3, "the cache fills to capacity");
    CheckEq(dp.cache().stats().evictions, 0, "nothing evicted yet");

    // Touch 1 so that 2 is the least recently used, then overflow.
    Check(dp.Run(1).from_cache, "1 is still cached");
    dp.Run(4);
    CheckEq(dp.cache().Size(), 3, "the cache never exceeds capacity");
    CheckEq(dp.cache().stats().evictions, 1, "one eviction");
    Check(dp.cache().Peek(0, 2) == nullptr, "the least recently used entry went");
    Check(dp.cache().Peek(0, 1) != nullptr, "the touched entry stayed");
    Check(dp.cache().Peek(0, 3) != nullptr, "3 stayed");
    Check(dp.cache().Peek(0, 4) != nullptr, "4 was inserted");

    // Shrinking the capacity evicts down to it immediately.
    dp.cache().SetCapacity(1);
    CheckEq(dp.cache().Size(), 1, "shrinking evicts down to the new capacity");
    Check(dp.cache().Peek(0, 4) != nullptr, "the most recent entry survived");

    // Capacity zero means no caching at all.
    dp.cache().SetCapacity(0);
    dp.Run(9);
    CheckEq(dp.cache().Size(), 0, "capacity zero caches nothing");
}

// The case the whole revalidator exists for: a higher-priority rule arrives and
// a cached answer becomes wrong.
void TestRevalidationCatchesAStaleEntry() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie answer = w.Add("constant", "value", "42", "answer");
    w.pipeline.AddRule(0, OutputRule(10, 0, 0, twice));  // wildcard, doubles

    ft::Datapath dp(&w.functions, &w.pipeline);
    Check(dp.policy() == ft::RevalidationPolicy::OnChange, "revalidation is on by default");

    CheckEq(dp.Run(7).walk.output, 14, "7 doubles to 14");
    Check(dp.Run(7).from_cache, "and is cached");

    // A higher-priority rule now claims input 7. The cached 14 is wrong.
    ft::RevalidationReport report;
    dp.AddRule(0, OutputRule(100, 7, 0xFF, answer), &report);

    CheckEq(report.checked, 1, "the sweep checked the entry");
    CheckEq(report.repaired, 1, "and found it stale");
    CheckEq(report.confirmed, 0, "nothing was confirmed");
    CheckEq(report.dropped, 0, "nothing was dropped");
    CheckEq(dp.cache().stats().invalidations, 1, "the cache counted the invalidation");

    // The repaired entry serves the new answer, and it is still a hit.
    const ft::Datapath::Lookup after = dp.Run(7);
    Check(after.from_cache, "the repaired entry is still cached");
    CheckEq(after.walk.output, 42, "and serves the new answer");

    // A cached answer that the change does not affect is confirmed, not repaired.
    CheckEq(dp.Run(8).walk.output, 16, "8 still doubles");
    ft::RevalidationReport second;
    dp.AddRule(0, OutputRule(100, 9, 0xFF, answer), &second);
    CheckEq(second.repaired, 0, "an unrelated rule repairs nothing");
    Check(second.confirmed >= 1, "the unaffected entries are confirmed");
    CheckEq(dp.Run(8).walk.output, 16, "8 is unchanged");
}

void TestRevalidationDropsWhatNoLongerAnswers() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::RuleId only = w.pipeline.AddRule(0, OutputRule(10, 4, 0xFF, twice));

    ft::Datapath dp(&w.functions, &w.pipeline);
    CheckEq(dp.Run(4).walk.output, 8, "4 doubles to 8");
    CheckEq(dp.cache().Size(), 1, "and is cached");

    // Remove the only rule that matched it: there is no answer any more.
    ft::RevalidationReport report;
    Check(dp.RemoveRule(0, only, &report), "the rule was removed");
    CheckEq(report.checked, 1, "the sweep checked the entry");
    CheckEq(report.dropped, 1, "and dropped it");
    CheckEq(dp.cache().Size(), 0, "the entry is gone from the cache");
    Check(!dp.Run(4).walk.ok(), "the input now has no answer");

    // The same thing when the function behind a live rule disappears.
    const ft::RuleId wild = dp.AddRule(0, OutputRule(0, 0, 0, twice));
    (void)wild;
    CheckEq(dp.Run(5).walk.output, 10, "5 doubles to 10");
    Check(w.functions.Remove(twice), "remove the function the rule uses");
    const ft::RevalidationReport manual = dp.Revalidate();
    CheckEq(manual.dropped, 1, "revalidation drops the unanswerable entry");
    CheckEq(dp.cache().Size(), 0, "the cache is empty");
}

// Two rules, one cached entry each. Deleting one rule must leave exactly one
// entry in the cache: the one that depended on the deleted rule is dropped, and
// the other is untouched.
void TestTwoRulesThenDeleteOne() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie plus7 = w.Add("offset", "delta", "7", "plus7");

    ft::Datapath dp(&w.functions, &w.pipeline);

    // Two rules, each claiming one input and nothing else. No wildcard, so when
    // a rule goes away its input has no answer at all.
    const ft::RuleId rule_a = dp.AddRule(0, OutputRule(10, 4, 0xFF, twice));
    const ft::RuleId rule_b = dp.AddRule(0, OutputRule(10, 5, 0xFF, plus7));
    Check(rule_a != rule_b, "the two rules have different ids");
    CheckEq(w.pipeline.RuleCount(), 2, "two rules are installed");

    // One lookup each, so the cache holds exactly two entries.
    CheckEq(dp.Run(4).walk.output, 8, "input 4 doubles to 8");
    CheckEq(dp.Run(5).walk.output, 12, "input 5 gains 7 to make 12");
    CheckEq(dp.cache().Size(), 2, "two entries are cached");
    CheckEq(dp.cache().stats().misses, 2, "both were misses");
    Check(dp.cache().Peek(0, 4) != nullptr, "input 4 is cached");
    Check(dp.cache().Peek(0, 5) != nullptr, "input 5 is cached");

    // Each entry depends on its own rule, one hop deep.
    const ft::PathCache::Entry* entry_a = dp.cache().Peek(0, 4);
    const ft::PathCache::Entry* entry_b = dp.cache().Peek(0, 5);
    Check(entry_a != nullptr && entry_a->path.size() == 1 &&
              entry_a->path[0].rule == rule_a,
          "the entry for 4 records rule a");
    Check(entry_b != nullptr && entry_b->path.size() == 1 &&
              entry_b->path[0].rule == rule_b,
          "the entry for 5 records rule b");

    // Delete the first rule. Revalidation runs because both entries went
    // through table 0, so both are checked, but only one has lost its answer.
    ft::RevalidationReport report;
    Check(dp.RemoveRule(0, rule_a, &report), "rule a was deleted");
    CheckEq(w.pipeline.RuleCount(), 1, "one rule is left");

    CheckEq(report.checked, 2, "both entries were checked");
    CheckEq(report.dropped, 1, "one entry was dropped");
    CheckEq(report.confirmed, 1, "the other was confirmed");
    CheckEq(report.repaired, 0, "nothing needed repairing");
    CheckEq(report.skipped, 0, "both went through the changed table");

    // The point of the test: exactly one entry is left, and it is the right one.
    CheckEq(dp.cache().Size(), 1, "exactly one entry is left in the cache");
    Check(dp.cache().Peek(0, 4) == nullptr, "the entry for 4 is gone");
    Check(dp.cache().Peek(0, 5) != nullptr, "the entry for 5 survived");
    CheckEq(dp.cache().stats().invalidations, 1, "one invalidation was counted");

    // The surviving entry still serves from cache, and the dropped input now
    // has no answer at all rather than a stale one.
    const ft::Datapath::Lookup survivor = dp.Run(5);
    Check(survivor.from_cache, "the surviving entry is still a hit");
    CheckEq(survivor.walk.output, 12, "and still returns 12");

    const ft::Datapath::Lookup gone = dp.Run(4);
    Check(!gone.from_cache, "the dropped input is not served from cache");
    Check(!gone.walk.ok(), "and has no answer now");
    Check(gone.walk.status == ft::WalkStatus::TableMiss, "it is a table miss");
    CheckEq(dp.cache().Size(), 1, "a failed walk adds nothing to the cache");

    // Deleting the second rule empties the cache.
    ft::RevalidationReport last;
    Check(dp.RemoveRule(0, rule_b, &last), "rule b was deleted");
    CheckEq(last.dropped, 1, "the last entry was dropped");
    CheckEq(dp.cache().Size(), 0, "the cache is empty");
    CheckEq(w.pipeline.RuleCount(), 0, "no rules are left");
}

void TestOnlyAffectedTablesAreChecked() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie plus1 = w.Add("offset", "delta", "1", "plus1");

    // Table 0 chains into table 1; table 5 is reachable only by asking for it.
    w.pipeline.AddRule(0, GotoRule(10, 0, 0, twice, 1));
    w.pipeline.AddRule(1, OutputRule(10, 0, 0, plus1));
    w.pipeline.AddRule(5, OutputRule(10, 0, 0, plus1));

    ft::Datapath dp(&w.functions, &w.pipeline);
    CheckEq(dp.Run(10, 0).walk.output, 21, "10 -> 20 -> 21 through tables 0 and 1");
    CheckEq(dp.Run(30, 5).walk.output, 31, "30 -> 31 through table 5");
    CheckEq(dp.cache().Size(), 2, "both are cached");

    Check(dp.cache().EntriesTouching(1).size() == 1, "one entry touched table 1");
    Check(dp.cache().EntriesTouching(5).size() == 1, "one entry touched table 5");
    Check(dp.cache().EntriesTouching(9).empty(), "nothing touched table 9");

    // A change in table 5 must not re-walk the entry that never went there.
    ft::RevalidationReport report;
    dp.AddRule(5, OutputRule(0, 0, 0, twice), &report);
    CheckEq(report.checked, 1, "only the entry that used table 5 was checked");
    CheckEq(report.skipped, 1, "the other entry was skipped");

    // A change in table 1 reaches the chained entry, two hops deep.
    ft::RevalidationReport deep;
    dp.AddRule(1, OutputRule(100, 20, 0xFF, twice), &deep);
    CheckEq(deep.checked, 1, "the chained entry was checked");
    CheckEq(deep.repaired, 1, "and repaired: table 1 now doubles 20 instead of adding 1");
    CheckEq(dp.Run(10, 0).walk.output, 40, "10 -> 20 -> 40 after the change");
}

void TestManualPolicy() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie answer = w.Add("constant", "value", "42", "answer");
    w.pipeline.AddRule(0, OutputRule(10, 0, 0, twice));

    ft::Datapath dp(&w.functions, &w.pipeline);
    dp.SetPolicy(ft::RevalidationPolicy::Manual);
    CheckEq(dp.Run(7).walk.output, 14, "7 doubles");

    // Under Manual the sweep does not run, so the stale answer is served. This
    // is the behaviour to measure against, not the one to ship.
    ft::RevalidationReport report;
    dp.AddRule(0, OutputRule(100, 7, 0xFF, answer), &report);
    CheckEq(report.checked, 0, "no sweep ran");
    CheckEq(dp.Run(7).walk.output, 14, "the stale answer is still served");

    // Asking for it explicitly finds the staleness.
    const ft::RevalidationReport manual = dp.Revalidate();
    CheckEq(manual.checked, 1, "the manual sweep checked the entry");
    CheckEq(manual.repaired, 1, "and repaired it");
    CheckEq(dp.Run(7).walk.output, 42, "the fresh answer is served now");
}

// Whatever the cache says must equal what a full walk says, for every input, at
// every point in a sequence of rule changes.
void TestCacheNeverDisagreesWithThePipeline() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie thrice = w.Add("scale", "factor", "3", "thrice");
    const ft::Cookie plus7 = w.Add("offset", "delta", "7", "plus7");
    const ft::Cookie answer = w.Add("constant", "value", "42", "answer");
    const ft::Cookie cookies[] = {twice, thrice, plus7, answer};

    w.pipeline.AddRule(0, GotoRule(0, 0, 0, twice, 1));
    w.pipeline.AddRule(1, OutputRule(0, 0, 0, plus7));

    ft::Datapath dp(&w.functions, &w.pipeline, 64);

    // A reference pipeline with no cache in front of it.
    ft::Pipeline& truth = w.pipeline;

    std::size_t compared = 0;
    for (int round = 0; round < 12; ++round) {
        // Install a rule that claims some slice of the inputs.
        const ft::TableId table = round % 2;
        const std::uint64_t match = static_cast<std::uint64_t>(round % 7);
        ft::Rule r = OutputRule(static_cast<std::uint32_t>(50 + round), match, 0x7,
                                cookies[round % 4]);
        if (table == 0 && round % 3 == 0) {
            r.action = ft::Action::Goto;
            r.next_table = 1;
        }
        dp.AddRule(table, r);

        for (std::uint64_t x = 0; x < 40; ++x) {
            const ft::Datapath::Lookup got = dp.Run(x);
            const ft::Walk want = truth.Run(w.functions, x, 0);
            ++compared;
            if (got.walk.ok() != want.ok()) {
                Check(false, "cache and pipeline disagree on success for input " +
                                 std::to_string(x));
                continue;
            }
            if (want.ok() && got.walk.output != want.output) {
                Check(false, "cache and pipeline disagree on input " +
                                 std::to_string(x));
            }
        }
    }
    Check(compared == 12 * 40, "every input was compared in every round");
    Check(dp.cache().stats().hits > 0, "the cache actually served hits");
    ++g_checks;  // the loop's own comparisons count as one more passing check
}

}  // namespace

int main() {
    TestHitMatchesWalk();
    TestStartTableIsPartOfTheKey();
    TestOnlySuccessfulWalksAreCached();
    TestEvictionIsLeastRecentlyUsed();
    TestRevalidationCatchesAStaleEntry();
    TestRevalidationDropsWhatNoLongerAnswers();
    TestTwoRulesThenDeleteOne();
    TestOnlyAffectedTablesAreChecked();
    TestManualPolicy();
    TestCacheNeverDisagreesWithThePipeline();

    std::printf("\ncache tests: %d checks, %d failure(s)\n", g_checks, g_failures);
    if (g_failures == 0) {
        std::printf("PASS\n");
        return 0;
    }
    std::printf("FAILED\n");
    return 1;
}
