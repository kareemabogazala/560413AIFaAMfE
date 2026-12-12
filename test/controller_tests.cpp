// Tests for the control plane: the controller handle, bundles, and traffic
// running against the datapath while rules change underneath it.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "cache.h"
#include "controller.h"
#include "function_table.h"
#include "pipeline.h"
#include "registry.h"
#include "traffic.h"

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

// --- the controller ---------------------------------------------------------

void TestContextInit() {
    World w;
    ft::Datapath dp(&w.functions, &w.pipeline);
    ft::Controller ctl(&dp, &w.functions, &w.pipeline, "ctl-0");
    Check(ctl.name() == "ctl-0", "the controller carries its name");

    ft::Controller::Context ctx;
    ctx.cache_capacity = 64;
    ctx.policy = ft::RevalidationPolicy::Manual;
    ctx.caching = true;
    ctl.Init(ctx);

    CheckEq(dp.cache().capacity(), 64, "init set the cache capacity");
    Check(dp.policy() == ft::RevalidationPolicy::Manual, "init set the policy");
    Check(dp.caching(), "init left caching on");
    CheckEq(ctl.context().cache_capacity, 64, "the context remembers its settings");
}

void TestSingleChangeIsABundleOfOne() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    ft::Datapath dp(&w.functions, &w.pipeline);
    ft::Controller ctl(&dp, &w.functions, &w.pipeline);

    const ft::CommitReport r = ctl.AddRule(0, OutputRule(10, 0, 0, twice));
    Check(r.ok, "a single add commits: " + r.error);
    CheckEq(r.staged, 1, "one change staged");
    CheckEq(r.applied, 1, "one change applied");
    CheckEq(r.added.size(), 1, "one rule id came back");
    CheckEq(r.tables.size(), 1, "one table touched");
    CheckEq(w.pipeline.RuleCount(), 1, "the rule is installed");
    CheckEq(dp.Run(21).walk.output, 42, "and it answers");

    const ft::CommitReport d = ctl.DeleteRule(0, r.added[0]);
    Check(d.ok, "a single delete commits: " + d.error);
    CheckEq(w.pipeline.RuleCount(), 0, "the rule is gone");

    // Deleting something that is not there is refused, and nothing changes.
    const ft::CommitReport bad = ctl.DeleteRule(0, 999);
    Check(!bad.ok, "deleting a missing rule is refused");
    Check(!bad.error.empty(), "and says why");

    const ft::Controller::Stats s = ctl.stats();
    CheckEq(s.bundles_committed, 2, "two bundles committed");
    CheckEq(s.bundles_rejected, 1, "one rejected");
    CheckEq(s.rules_added, 1, "one rule added");
    CheckEq(s.rules_deleted, 1, "one rule deleted");
}

void TestBundleStagesAndCommits() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie plus7 = w.Add("offset", "delta", "7", "plus7");
    ft::Datapath dp(&w.functions, &w.pipeline);
    ft::Controller ctl(&dp, &w.functions, &w.pipeline);

    const ft::BundleId b = ctl.OpenBundle();
    Check(ctl.IsOpen(b), "the bundle is open");
    std::string error;
    Check(ctl.StageAdd(b, 0, OutputRule(10, 0, 0, twice), &error), "stage one: " + error);
    Check(ctl.StageAdd(b, 1, OutputRule(10, 0, 0, plus7), &error), "stage two: " + error);
    Check(ctl.StageAddByName(b, 2, 10, 0, 0, "twice", false, 0, &error),
          "stage by name: " + error);
    CheckEq(ctl.StagedCount(b), 3, "three changes staged");

    // Nothing is applied until the commit.
    CheckEq(w.pipeline.RuleCount(), 0, "staging applies nothing");

    const ft::CommitReport r = ctl.Commit(b);
    Check(r.ok, "the bundle commits: " + r.error);
    CheckEq(r.staged, 3, "three staged");
    CheckEq(r.applied, 3, "three applied");
    CheckEq(r.tables.size(), 3, "three tables touched");
    CheckEq(w.pipeline.RuleCount(), 3, "three rules installed");
    Check(!ctl.IsOpen(b), "the bundle is closed after commit");
    Check(!ctl.Commit(b).ok, "committing it twice is refused");

    CheckEq(dp.Run(5, 0).walk.output, 10, "table 0 doubles");
    CheckEq(dp.Run(5, 1).walk.output, 12, "table 1 adds seven");
}

void TestDiscard() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    ft::Datapath dp(&w.functions, &w.pipeline);
    ft::Controller ctl(&dp, &w.functions, &w.pipeline);

    const ft::BundleId b = ctl.OpenBundle();
    std::string error;
    for (int i = 0; i < 5; ++i) {
        Check(ctl.StageAdd(b, 0, OutputRule(static_cast<std::uint32_t>(i), 0, 0, twice),
                           &error),
              "stage: " + error);
    }
    CheckEq(ctl.StagedCount(b), 5, "five staged");
    Check(ctl.DiscardBundle(b), "the bundle is discarded");
    Check(!ctl.IsOpen(b), "and closed");
    CheckEq(w.pipeline.RuleCount(), 0, "nothing was applied");
    Check(!ctl.DiscardBundle(b), "discarding it twice is refused");
    CheckEq(ctl.stats().bundles_discarded, 1, "one discard counted");
}

// All or nothing: one bad change and none of the bundle is applied.
void TestBundleRejectionAppliesNothing() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    ft::Datapath dp(&w.functions, &w.pipeline);
    ft::Controller ctl(&dp, &w.functions, &w.pipeline);

    const ft::CommitReport first = ctl.AddRule(0, OutputRule(10, 0, 0, twice));
    Check(first.ok, "a rule is installed to begin with");
    CheckEq(dp.Run(21).walk.output, 42, "it answers");

    // Five good changes and one delete of a rule that does not exist.
    const ft::BundleId b = ctl.OpenBundle();
    std::string error;
    for (int i = 0; i < 5; ++i) {
        Check(ctl.StageAdd(b, 0, OutputRule(static_cast<std::uint32_t>(100 + i),
                                            static_cast<std::uint64_t>(i), 0xFF, twice),
                           &error),
              "stage good change: " + error);
    }
    Check(ctl.StageDelete(b, 0, 4242, &error), "staging a doomed delete is allowed");
    CheckEq(ctl.StagedCount(b), 6, "six staged");

    const ft::CommitReport r = ctl.Commit(b);
    Check(!r.ok, "the bundle is rejected");
    Check(!r.error.empty(), "with a reason: " + r.error);
    CheckEq(r.applied, 0, "nothing was applied");
    CheckEq(w.pipeline.RuleCount(), 1, "the table is exactly as it was");
    CheckEq(dp.Run(21).walk.output, 42, "and still answers the same");
    CheckEq(ctl.stats().bundles_rejected, 1, "one rejection counted");

    // A function that does not exist is caught at staging, not at commit.
    const ft::BundleId c = ctl.OpenBundle();
    ft::Rule phantom = OutputRule(10, 0, 0, 9999);
    Check(!ctl.StageAdd(c, 0, phantom, &error), "an unknown cookie is refused at staging");
    Check(!ctl.StageAddByName(c, 0, 10, 0, 0, "nosuchfunction", false, 0, &error),
          "an unknown name is refused at staging");
    CheckEq(ctl.StagedCount(c), 0, "nothing was staged");
    ctl.DiscardBundle(c);
}

// The reason bundles exist: one revalidation pass, however many changes.
void TestOneSweepPerBundleInline() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    ft::Datapath dp(&w.functions, &w.pipeline, 256);
    ft::Controller ctl(&dp, &w.functions, &w.pipeline);

    ft::Controller::Context ctx;
    ctx.cache_capacity = 256;
    ctx.policy = ft::RevalidationPolicy::OnChange;
    ctl.Init(ctx);

    ctl.AddRule(0, OutputRule(10, 0, 0, twice));  // a floor that answers everything
    for (std::uint64_t x = 0; x < 50; ++x) dp.Run(x);
    CheckEq(dp.cache().Size(), 50, "fifty entries cached");

    const std::uint64_t sweeps_before = dp.sweeps();

    // One hundred changes, one bundle, one table.
    const ft::BundleId b = ctl.OpenBundle();
    std::string error;
    for (int i = 0; i < 100; ++i) {
        ctl.StageAdd(b, 0, OutputRule(static_cast<std::uint32_t>(1000 + i),
                                      static_cast<std::uint64_t>(9000 + i), 0xFFFF, twice),
                     &error);
    }
    const ft::CommitReport r = ctl.Commit(b);
    Check(r.ok, "the bundle commits: " + r.error);
    Check(r.swept_inline, "the sweep ran inline");

    CheckEq(dp.sweeps() - sweeps_before, 1, "one hundred changes cost one sweep");
    CheckEq(r.sweep.checked, 50, "the sweep re-walked each cached entry once");
    CheckEq(r.sweep.repaired, 0, "the new rules match nothing in the traffic");

    // The same hundred changes one at a time would be a hundred sweeps.
    const std::uint64_t before_each = dp.sweeps();
    for (int i = 0; i < 100; ++i) {
        ctl.AddRule(0, OutputRule(static_cast<std::uint32_t>(2000 + i),
                                  static_cast<std::uint64_t>(7000 + i), 0xFFFF, twice));
    }
    CheckEq(dp.sweeps() - before_each, 100, "one at a time is one sweep each");
}

void TestOneSweepPerBundleBackground() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    ft::Datapath dp(&w.functions, &w.pipeline, 256);
    ft::Controller ctl(&dp, &w.functions, &w.pipeline);

    ft::Controller::Context ctx;
    ctx.cache_capacity = 256;
    ctx.policy = ft::RevalidationPolicy::Background;
    ctx.interval = std::chrono::seconds(60);  // never fires by itself
    ctl.Init(ctx);

    ctl.AddRule(0, OutputRule(10, 0, 0, twice));
    ctl.AddRule(1, OutputRule(10, 0, 0, twice));
    for (std::uint64_t x = 0; x < 20; ++x) {
        dp.Run(x, 0);
        dp.Run(x, 1);
    }
    CheckEq(dp.cache().Size(), 40, "forty entries cached");

    // A bundle spanning two tables, 200 changes.
    const ft::BundleId b = ctl.OpenBundle();
    std::string error;
    for (int i = 0; i < 200; ++i) {
        ctl.StageAdd(b, static_cast<ft::TableId>(i % 2),
                     OutputRule(static_cast<std::uint32_t>(1000 + i),
                                static_cast<std::uint64_t>(9000 + i), 0xFFFF, twice),
                     &error);
    }
    const ft::Revalidator::Stats before = dp.revalidator()->stats();
    const ft::CommitReport r = ctl.Commit(b);
    Check(r.ok, "the bundle commits: " + r.error);
    Check(!r.swept_inline, "no inline sweep under the background policy");
    CheckEq(r.tables.size(), 2, "two tables touched");

    const ft::Revalidator::Stats after_commit = dp.revalidator()->stats();
    CheckEq(after_commit.marks - before.marks, 2,
            "200 changes raised two marks: one per table, not one per change");
    CheckEq(after_commit.pending, 2, "both tables are pending");
    CheckEq(after_commit.passes, 0, "nothing swept yet");

    dp.revalidator()->WaitIdle();
    const ft::Revalidator::Stats done = dp.revalidator()->stats();
    CheckEq(done.passes, 1, "the whole bundle cost one pass");
    CheckEq(done.tables_swept, 2, "which swept the two dirty tables");
    CheckEq(done.pending, 0, "nothing left pending");

    ctl.Init([&] {
        ft::Controller::Context stop = ctx;
        stop.policy = ft::RevalidationPolicy::Manual;
        return stop;
    }());  // stops the thread
}

// Atomicity, observed from outside: a reader must never see a state in which
// part of a bundle has been applied.
//
// The bundle deletes the only rule that answers and installs a replacement in
// the same breath. Applied one at a time, a reader between the two would get a
// table miss. Applied as a bundle, it must never see one.
void TestTrafficNeverSeesAPartialBundle() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    const ft::Cookie thrice = w.Add("scale", "factor", "3", "thrice");
    ft::Datapath dp(&w.functions, &w.pipeline, 512);
    ft::Controller ctl(&dp, &w.functions, &w.pipeline);

    ft::Controller::Context ctx;
    ctx.cache_capacity = 512;
    ctx.policy = ft::RevalidationPolicy::OnChange;
    ctl.Init(ctx);

    ft::CommitReport current = ctl.AddRule(0, OutputRule(10, 0, 0, twice));
    Check(current.ok, "the first rule is installed");

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> seen{0};
    std::atomic<std::uint64_t> holes{0};     // a lookup with no answer at all
    std::atomic<std::uint64_t> strangers{0}; // an answer that is neither 2x nor 3x

    std::vector<std::thread> readers;
    for (int t = 0; t < 3; ++t) {
        readers.emplace_back([&dp, &stop, &seen, &holes, &strangers] {
            while (!stop.load()) {
                for (std::uint64_t x = 1; x < 32; ++x) {
                    const ft::Datapath::Lookup r = dp.Run(x);
                    seen.fetch_add(1, std::memory_order_relaxed);
                    if (!r.walk.ok()) {
                        holes.fetch_add(1, std::memory_order_relaxed);
                    } else if (r.walk.output != x * 2 && r.walk.output != x * 3) {
                        strangers.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }

    // Swap the rule back and forth, each swap a delete and an add in one bundle.
    for (int i = 0; i < 200; ++i) {
        const ft::Cookie next = (i % 2 == 0) ? thrice : twice;
        const ft::BundleId b = ctl.OpenBundle();
        std::string error;
        Check(ctl.StageDelete(b, 0, current.added[0], &error) ||
                  !error.empty(),
              "stage the delete");
        ctl.StageAdd(b, 0, OutputRule(10, 0, 0, next), &error);
        current = ctl.Commit(b);
        if (!current.ok) {
            stop.store(true);
            Check(false, "a swap bundle was rejected: " + current.error);
            break;
        }
    }

    stop.store(true);
    for (std::thread& t : readers) t.join();

    Check(seen.load() > 1000, "the readers did a meaningful amount of work");
    CheckEq(holes.load(), 0, "no reader ever saw the table without a rule");
    CheckEq(strangers.load(), 0, "every answer came from one rule or the other");
}

// --- traffic ----------------------------------------------------------------

void TestTrafficIsReproducible() {
    ft::TrafficConfig config;
    config.seed = 7;
    config.keyspace = 100;
    config.threads = 2;

    // The sequence is a pure function of seed, thread and index.
    for (std::size_t thread = 0; thread < 2; ++thread) {
        for (std::uint64_t i = 0; i < 10; ++i) {
            const std::uint64_t a = ft::TrafficKey(config, thread, i);
            const std::uint64_t b = ft::TrafficKey(config, thread, i);
            CheckEq(a, b, "the same thread and index gives the same key");
            Check(a < config.keyspace, "the key is inside the keyspace");
        }
    }

    ft::TrafficConfig other = config;
    other.seed = 8;
    std::size_t different = 0;
    for (std::uint64_t i = 0; i < 50; ++i) {
        if (ft::TrafficKey(config, 0, i) != ft::TrafficKey(other, 0, i)) ++different;
    }
    Check(different > 25, "another seed gives a different sequence");

    // Two threads do not walk in lockstep.
    std::size_t same = 0;
    for (std::uint64_t i = 0; i < 50; ++i) {
        if (ft::TrafficKey(config, 0, i) == ft::TrafficKey(config, 1, i)) ++same;
    }
    Check(same < 25, "the threads draw different keys");
}

void TestTrafficRunsAndCounts() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    ft::Datapath dp(&w.functions, &w.pipeline, 256);
    ft::Controller ctl(&dp, &w.functions, &w.pipeline);
    ctl.AddRule(0, OutputRule(10, 0, 0, twice));

    ft::TrafficConfig config;
    config.seed = 1;
    config.keyspace = 50;  // small, so most lookups repeat
    config.threads = 2;
    config.lookups_per_thread = 2000;

    ft::TrafficSource traffic(&dp, config);
    const ft::TrafficStats stats = traffic.RunToCompletion();

    CheckEq(stats.lookups, 4000, "every lookup was counted");
    CheckEq(stats.failed, 0, "the floor rule answered all of them");
    CheckEq(stats.hits + stats.misses, stats.lookups, "hits and misses add up");
    Check(stats.misses <= config.keyspace,
          "at most one miss per distinct key: the rest are hits");
    Check(stats.hit_rate() > 0.9, "a 50 key traffic over 4000 lookups mostly hits");
    Check(stats.per_second() > 0.0, "a rate was measured");
}

// Traffic running while the control plane installs rules in bundles: the
// headline case this whole layer exists for.
void TestTrafficDuringBundledChurn() {
    World w;
    const ft::Cookie twice = w.Add("scale", "factor", "2", "twice");
    ft::Datapath dp(&w.functions, &w.pipeline, 1024);
    ft::Controller ctl(&dp, &w.functions, &w.pipeline);

    ft::Controller::Context ctx;
    ctx.cache_capacity = 1024;
    ctx.policy = ft::RevalidationPolicy::Background;
    ctx.interval = std::chrono::milliseconds(5);
    ctl.Init(ctx);
    ctl.AddRule(0, OutputRule(10, 0, 0, twice));

    ft::TrafficConfig config;
    config.seed = 42;
    config.keyspace = 200;
    config.threads = 2;

    ft::TrafficSource traffic(&dp, config);
    traffic.Start();

    // Ten bundles of fifty rules each, while the traffic runs.
    for (int round = 0; round < 10; ++round) {
        const ft::BundleId b = ctl.OpenBundle();
        std::string error;
        for (int i = 0; i < 50; ++i) {
            ctl.StageAdd(b, 0,
                         OutputRule(static_cast<std::uint32_t>(100 + round * 50 + i),
                                    static_cast<std::uint64_t>(100000 + round * 50 + i),
                                    0xFFFFF, twice),
                         &error);
        }
        const ft::CommitReport r = ctl.Commit(b);
        Check(r.ok, "bundle commits during traffic: " + r.error);
    }

    traffic.Stop();
    const ft::TrafficStats stats = traffic.stats();
    Check(stats.lookups > 0, "the traffic ran");
    CheckEq(stats.failed, 0, "no lookup went unanswered during the churn");

    CheckEq(w.pipeline.RuleCount(), 501, "all five hundred rules plus the floor");
    CheckEq(ctl.stats().bundles_committed, 11, "eleven bundles committed");
    CheckEq(ctl.stats().rules_added, 501, "five hundred and one rules added");

    // Once everything is quiet the cache must agree with the pipeline.
    dp.revalidator()->WaitIdle();
    ft::Controller::Context stop = ctx;
    stop.policy = ft::RevalidationPolicy::Manual;
    ctl.Init(stop);

    std::size_t disagreements = 0;
    for (std::uint64_t x = 0; x < config.keyspace; ++x) {
        const ft::PathCache::Entry* entry = dp.cache().Peek(0, x);
        if (entry == nullptr) continue;
        const ft::Walk truth = w.pipeline.Run(w.functions, x, 0);
        if (!truth.ok() || truth.output != entry->output) ++disagreements;
    }
    CheckEq(disagreements, 0, "after the churn the cache matches the pipeline");
}

}  // namespace

int main() {
    TestContextInit();
    TestSingleChangeIsABundleOfOne();
    TestBundleStagesAndCommits();
    TestDiscard();
    TestBundleRejectionAppliesNothing();
    TestOneSweepPerBundleInline();
    TestOneSweepPerBundleBackground();
    TestTrafficNeverSeesAPartialBundle();
    TestTrafficIsReproducible();
    TestTrafficRunsAndCounts();
    TestTrafficDuringBundledChurn();

    std::printf("\ncontroller tests: %d checks, %d failure(s)\n", g_checks, g_failures);
    if (g_failures == 0) {
        std::printf("PASS\n");
        return 0;
    }
    std::printf("FAILED\n");
    return 1;
}
