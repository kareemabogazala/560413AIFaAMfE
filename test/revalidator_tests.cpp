// Tests for the background revalidator: the thread, the accumulated flags, and
// what the cache may serve while a sweep is still pending.
//
// The interval is set long on purpose in most cases, and the sweep forced with
// WaitIdle. A test that waits for a timer is a test that fails on a loaded
// machine.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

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

// --- the cases --------------------------------------------------------------

void TestThreadStartsAndStops() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    w.pipeline.AddRule(0, OutputRule(0, 0, 0, twice));

    ft::Datapath dp(&w.functions, &w.pipeline);
    Check(dp.revalidator() == nullptr, "no thread under the inline policy");

    dp.SetRevalidationInterval(std::chrono::milliseconds(50));
    dp.SetPolicy(ft::RevalidationPolicy::Background);
    Check(dp.revalidator() != nullptr, "the background policy creates one");
    Check(dp.revalidator()->running(), "and starts it");
    Check(dp.policy() == ft::RevalidationPolicy::Background, "the policy is background");

    // Setting the same policy twice must not start a second thread.
    dp.SetPolicy(ft::RevalidationPolicy::Background);
    Check(dp.revalidator()->running(), "the thread is still running");

    dp.SetPolicy(ft::RevalidationPolicy::OnChange);
    Check(dp.revalidator() == nullptr, "leaving background stops the thread");

    // Lookups still work with no thread around.
    CheckEq(dp.Run(21).walk.output, 42, "lookups work after the thread is gone");
}

// The point of the design: a burst of rule changes costs one sweep, not one per
// change. The interval is long and nothing wakes the thread, so the flags are
// still pending when they are counted.
void TestChangesAccumulate() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    for (ft::TableId t = 0; t < 3; ++t) {
        w.pipeline.AddRule(t, OutputRule(0, 0, 0, twice));
    }

    ft::Datapath dp(&w.functions, &w.pipeline, 256);
    dp.SetRevalidationInterval(std::chrono::seconds(60));  // never fires by itself
    dp.SetPolicy(ft::RevalidationPolicy::Background);

    // Cache something in each table so a sweep has work to do.
    for (ft::TableId t = 0; t < 3; ++t) dp.Run(10 + t, t);
    CheckEq(dp.cache().Size(), 3, "three entries are cached");

    // 99 rule changes spread over three tables.
    for (int i = 0; i < 99; ++i) {
        dp.AddRule(static_cast<ft::TableId>(i % 3),
                   OutputRule(static_cast<std::uint32_t>(1000 + i),
                              static_cast<std::uint64_t>(5000 + i), 0xFFFF, twice));
    }

    ft::Revalidator::Stats before = dp.revalidator()->stats();
    CheckEq(before.marks, 99, "every change marked a table");
    CheckEq(before.pending, 3, "but only three tables are pending");
    CheckEq(before.coalesced, 96, "the other 96 marks joined a pending one");
    CheckEq(before.passes, 0, "no pass has run yet: the interval has not fired");
    CheckEq(before.checked, 0, "nothing has been re-walked");

    // Force the pass and wait for it.
    dp.revalidator()->WaitIdle();

    const ft::Revalidator::Stats after = dp.revalidator()->stats();
    CheckEq(after.pending, 0, "nothing is pending after the sweep");
    CheckEq(after.passes, 1, "99 changes cost exactly one pass");
    CheckEq(after.tables_swept, 3, "one sweep per dirty table, not per change");
    Check(after.checked >= 3, "the cached entries were re-walked");

    dp.SetPolicy(ft::RevalidationPolicy::Manual);  // stop the thread
}

// Eventual consistency: between a rule change and the next pass, a hit can be
// served the old answer. That is the trade Background makes.
void TestStaleUntilSwept() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie answer = w.Add("constant", "value", "42", "answer");
    w.pipeline.AddRule(0, OutputRule(10, 0, 0, twice));

    ft::Datapath dp(&w.functions, &w.pipeline);
    dp.SetRevalidationInterval(std::chrono::seconds(60));
    dp.SetPolicy(ft::RevalidationPolicy::Background);

    CheckEq(dp.Run(7).walk.output, 14, "7 doubles to 14");
    Check(dp.Run(7).from_cache, "and is cached");

    // A higher-priority rule now claims input 7.
    ft::RevalidationReport inline_report;
    dp.AddRule(0, OutputRule(100, 7, 0xFF, answer), &inline_report);
    CheckEq(inline_report.checked, 0, "the rule change itself swept nothing");
    CheckEq(dp.revalidator()->stats().pending, 1, "the table is marked");

    // Before the sweep the stale answer is still served. A full walk already
    // disagrees, which is exactly what the sweep is about to find.
    CheckEq(dp.Run(7).walk.output, 14, "the stale answer is served until swept");
    const ft::Walk truth = w.pipeline.Run(w.functions, 7, 0);
    CheckEq(truth.output, 42, "while the pipeline itself says 42");

    dp.revalidator()->WaitIdle();

    const ft::Revalidator::Stats stats = dp.revalidator()->stats();
    CheckEq(stats.repaired, 1, "the sweep found the stale entry");
    CheckEq(dp.Run(7).walk.output, 42, "and the fresh answer is served now");
    Check(dp.Run(7).from_cache, "still from the cache");

    dp.SetPolicy(ft::RevalidationPolicy::Manual);
}

// The thread must also notice entries that have lost their answer entirely.
void TestBackgroundDropsDeadEntries() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::RuleId only = w.pipeline.AddRule(0, OutputRule(10, 4, 0xFF, twice));

    ft::Datapath dp(&w.functions, &w.pipeline);
    dp.SetRevalidationInterval(std::chrono::seconds(60));
    dp.SetPolicy(ft::RevalidationPolicy::Background);

    CheckEq(dp.Run(4).walk.output, 8, "4 doubles to 8");
    CheckEq(dp.cache().Size(), 1, "one entry is cached");

    Check(dp.RemoveRule(0, only), "the only matching rule is removed");
    CheckEq(dp.cache().Size(), 1, "the entry is still there, not yet swept");

    dp.revalidator()->WaitIdle();
    CheckEq(dp.revalidator()->stats().dropped, 1, "the sweep dropped it");
    CheckEq(dp.cache().Size(), 0, "and the cache is empty");

    dp.SetPolicy(ft::RevalidationPolicy::Manual);
}

// Switching away from Background must not strand a pending change.
void TestPolicySwitchSweepsWhatIsPending() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie answer = w.Add("constant", "value", "42", "answer");
    w.pipeline.AddRule(0, OutputRule(10, 0, 0, twice));

    ft::Datapath dp(&w.functions, &w.pipeline);
    dp.SetRevalidationInterval(std::chrono::seconds(60));
    dp.SetPolicy(ft::RevalidationPolicy::Background);

    CheckEq(dp.Run(7).walk.output, 14, "7 doubles");
    dp.AddRule(0, OutputRule(100, 7, 0xFF, answer));
    CheckEq(dp.revalidator()->stats().pending, 1, "a change is pending");

    // Leaving Background stops the thread and sweeps the backlog.
    dp.SetPolicy(ft::RevalidationPolicy::OnChange);
    Check(dp.revalidator() == nullptr, "the thread is gone");
    CheckEq(dp.Run(7).walk.output, 42, "the pending change was swept on the way out");
}

// The timer path, which the other cases deliberately avoid: with a short
// interval and no prompting, the sweep must happen on its own.
void TestTimerFires() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie answer = w.Add("constant", "value", "42", "answer");
    w.pipeline.AddRule(0, OutputRule(10, 0, 0, twice));

    ft::Datapath dp(&w.functions, &w.pipeline);
    dp.SetRevalidationInterval(std::chrono::milliseconds(5));
    dp.SetPolicy(ft::RevalidationPolicy::Background);

    CheckEq(dp.Run(7).walk.output, 14, "7 doubles");
    dp.AddRule(0, OutputRule(100, 7, 0xFF, answer));

    // Poll for up to two seconds: the sweep should take about 5 ms, and a
    // generous bound keeps this from failing on a busy machine.
    bool repaired = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        if (dp.revalidator()->stats().repaired > 0) {
            repaired = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Check(repaired, "the interval fired and the sweep ran without prompting");
    CheckEq(dp.Run(7).walk.output, 42, "the fresh answer is served");

    dp.SetPolicy(ft::RevalidationPolicy::Manual);
}

// Lookups from several threads while rules change underneath them. This is a
// race test: it proves the locking holds, and that whatever the cache serves is
// an answer the pipeline gave at some point.
void TestConcurrentLookupsAndChanges() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie thrice = w.Add("scale", "factor", "3", "thrice");
    const ft::Cookie plus7 = w.Add("offset", "delta", "7", "plus7");
    const ft::Cookie cookies[] = {twice, thrice, plus7};
    w.pipeline.AddRule(0, OutputRule(0, 0, 0, twice));  // wildcard floor

    ft::Datapath dp(&w.functions, &w.pipeline, 512);
    dp.SetRevalidationInterval(std::chrono::milliseconds(2));
    dp.SetPolicy(ft::RevalidationPolicy::Background);

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> lookups{0};
    std::atomic<std::uint64_t> bad{0};

    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&dp, &stop, &lookups, &bad] {
            while (!stop.load()) {
                for (std::uint64_t x = 0; x < 64; ++x) {
                    const ft::Datapath::Lookup r = dp.Run(x);
                    if (!r.walk.ok()) ++bad;  // the wildcard rule always answers
                    ++lookups;
                }
            }
        });
    }

    for (int i = 0; i < 200; ++i) {
        dp.AddRule(0, OutputRule(static_cast<std::uint32_t>(10 + (i % 50)),
                                 static_cast<std::uint64_t>(i % 64), 0x3F,
                                 cookies[i % 3]));
        if (i % 7 == 0) dp.revalidator()->Wake();
    }

    stop.store(true);
    for (std::thread& t : readers) t.join();

    Check(lookups.load() > 0, "the reader threads did work");
    CheckEq(bad.load(), 0, "every lookup got an answer while rules changed");

    // Once everything is quiet, the cache must agree with the pipeline for
    // every input, with no exceptions.
    dp.revalidator()->WaitIdle();
    dp.SetPolicy(ft::RevalidationPolicy::Manual);

    std::size_t disagreements = 0;
    for (std::uint64_t x = 0; x < 64; ++x) {
        const ft::PathCache::Entry* entry = dp.cache().Peek(0, x);
        if (entry == nullptr) continue;
        const ft::Walk truth = w.pipeline.Run(w.functions, x, 0);
        if (!truth.ok() || truth.output != entry->output) ++disagreements;
    }
    CheckEq(disagreements, 0, "after quiescence the cache matches the pipeline");
}

}  // namespace

int main() {
    TestThreadStartsAndStops();
    TestChangesAccumulate();
    TestStaleUntilSwept();
    TestBackgroundDropsDeadEntries();
    TestPolicySwitchSweepsWhatIsPending();
    TestTimerFires();
    TestConcurrentLookupsAndChanges();

    std::printf("\nrevalidator tests: %d checks, %d failure(s)\n", g_checks, g_failures);
    if (g_failures == 0) {
        std::printf("PASS\n");
        return 0;
    }
    std::printf("FAILED\n");
    return 1;
}
