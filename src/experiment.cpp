#include "experiment.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

#include "cache.h"
#include "controller.h"
#include "function_table.h"
#include "pipeline.h"
#include "registry.h"
#include "traffic.h"

namespace ft {
namespace {

using Clock = std::chrono::steady_clock;

double MillisSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

bool ReadU64(const json::Value& parent, const char* key, std::uint64_t* out,
             std::string* error) {
    if (!parent.Has(key)) return true;  // absent: keep the default
    const json::Value& v = parent[key];
    if (!v.is_number()) {
        *error = std::string("'") + key + "' must be a number";
        return false;
    }
    const double n = v.AsNumber();
    if (n < 0 || n != std::floor(n)) {
        *error = std::string("'") + key + "' must be a non-negative whole number";
        return false;
    }
    *out = static_cast<std::uint64_t>(n);
    return true;
}

std::uint64_t Percentile(std::vector<std::uint64_t>& sorted, double p) {
    if (sorted.empty()) return 0;
    const double rank = p * static_cast<double>(sorted.size() - 1);
    const std::size_t index = static_cast<std::size_t>(rank + 0.5);
    return sorted[std::min(index, sorted.size() - 1)];
}

}  // namespace

bool ExperimentConfig::FromJson(const json::Value& value, ExperimentConfig* out,
                                std::string* error) {
    if (!value.is_object()) {
        *error = "the configuration must be a JSON object";
        return false;
    }
    ExperimentConfig c;

    // The three groups may be nested, as the brief describes them, or flat.
    // Flat is what an agent tends to emit; nested is what a person writes.
    const json::Value& workload = value.Has("workload") ? value["workload"] : value;
    const json::Value& system = value.Has("system") ? value["system"] : value;
    const json::Value& tuning = value.Has("tuning") ? value["tuning"] : value;

    std::uint64_t tables = c.tables;
    if (!ReadU64(workload, "seed", &c.seed, error) ||
        !ReadU64(workload, "keyspace", &c.keyspace, error) ||
        !ReadU64(workload, "lookups", &c.lookups, error) ||
        !ReadU64(system, "rules", &c.rules, error) ||
        !ReadU64(system, "tables", &tables, error) ||
        !ReadU64(system, "latency_sample_every", &c.latency_sample_every, error) ||
        !ReadU64(system, "latency_sample_batch", &c.latency_sample_batch, error) ||
        !ReadU64(system, "memory_budget_bytes", &c.memory_budget_bytes, error) ||
        !ReadU64(tuning, "cache_capacity", &c.cache_capacity, error) ||
        !ReadU64(tuning, "interval_ms", &c.interval_ms, error) ||
        !ReadU64(tuning, "bundle_size", &c.bundle_size, error) ||
        !ReadU64(tuning, "churn_changes", &c.churn_changes, error) ||
        !ReadU64(tuning, "churn_bundles", &c.churn_bundles, error)) {
        return false;
    }

    if (tuning.Has("policy")) {
        const json::Value& p = tuning["policy"];
        if (!p.is_string()) {
            *error = "'policy' must be a string";
            return false;
        }
        c.policy = p.AsString();
        if (c.policy != "onchange" && c.policy != "manual" && c.policy != "background") {
            *error = "'policy' must be onchange, manual or background";
            return false;
        }
    }

    if (tables == 0) {
        *error = "'tables' must be at least 1";
        return false;
    }
    if (tables > Pipeline::kMaxHops) {
        *error = "'tables' must be at most " + std::to_string(Pipeline::kMaxHops) +
                 ", the hop cap";
        return false;
    }
    if (c.keyspace == 0) {
        *error = "'keyspace' must be at least 1";
        return false;
    }
    if (c.bundle_size == 0) c.bundle_size = 1;
    if (c.latency_sample_batch == 0) c.latency_sample_batch = 1;
    if (c.churn_bundles == 0) c.churn_bundles = 1;

    c.tables = static_cast<std::uint32_t>(tables);
    *out = c;
    return true;
}

json::Value ExperimentConfig::ToJson() const {
    json::Value workload = json::Value::NewObject();
    workload.Set("seed", seed);
    workload.Set("keyspace", keyspace);
    workload.Set("lookups", lookups);

    json::Value system = json::Value::NewObject();
    system.Set("rules", rules);
    system.Set("tables", static_cast<std::uint64_t>(tables));
    system.Set("latency_sample_every", latency_sample_every);
    system.Set("latency_sample_batch", latency_sample_batch);
    system.Set("memory_budget_bytes", memory_budget_bytes);

    json::Value tuning = json::Value::NewObject();
    tuning.Set("cache_capacity", cache_capacity);
    tuning.Set("policy", policy);
    tuning.Set("interval_ms", interval_ms);
    tuning.Set("bundle_size", bundle_size);
    tuning.Set("churn_changes", churn_changes);
    tuning.Set("churn_bundles", churn_bundles);

    json::Value out = json::Value::NewObject();
    out.Set("workload", std::move(workload));
    out.Set("system", std::move(system));
    out.Set("tuning", std::move(tuning));
    return out;
}

json::Value RunExperiment(const ExperimentConfig& config) {
    json::Value result = json::Value::NewObject();
    result.Set("config", config.ToJson());

    const auto wall_start = Clock::now();

    // --- the system under test ---------------------------------------------
    const Registry registry = BuiltinRegistry();
    FunctionTable functions;
    Pipeline pipeline;

    std::string error;
    FunctionSpec twice;
    twice.kind = "scale";
    twice.name = "twice";
    twice.params.Set("factor", "2");
    const Cookie fn_twice = registry.Instantiate(twice, &functions, &error);

    FunctionSpec plus1;
    plus1.kind = "offset";
    plus1.name = "plus1";
    plus1.params.Set("delta", "1");
    const Cookie fn_plus1 = registry.Instantiate(plus1, &functions, &error);

    if (fn_twice == kNoCookie || fn_plus1 == kNoCookie) {
        result.Set("ok", false);
        result.Set("error", "could not build the functions: " + error);
        return result;
    }

    Datapath datapath(&functions, &pipeline, static_cast<std::size_t>(config.cache_capacity));
    Controller controller(&datapath, &functions, &pipeline, "experiment");

    Controller::Context context;
    context.cache_capacity = static_cast<std::size_t>(config.cache_capacity);
    context.caching = config.cache_capacity > 0;
    context.interval = std::chrono::milliseconds(config.interval_ms);
    context.policy = config.policy == "background" ? RevalidationPolicy::Background
                     : config.policy == "manual"   ? RevalidationPolicy::Manual
                                                   : RevalidationPolicy::OnChange;
    controller.Init(context);

    // --- install the rules ---------------------------------------------------
    // Every table gets a wildcard floor rule so no lookup goes unanswered, and
    // the last table outputs while the others goto the next one. The exact-match
    // rules on top are what make a lookup scan: they are the table width the
    // cache is there to skip past.
    const auto install_start = Clock::now();
    {
        const BundleId bundle = controller.OpenBundle();
        std::string staging_error;
        for (std::uint32_t t = 0; t < config.tables; ++t) {
            Rule floor;
            floor.priority = 0;
            floor.match = 0;
            floor.mask = 0;
            floor.cookie = (t + 1 == config.tables) ? fn_twice : fn_plus1;
            floor.action = (t + 1 == config.tables) ? Action::Output : Action::Goto;
            floor.next_table = t + 1;
            controller.StageAdd(bundle, t, floor, &staging_error);
        }
        const CommitReport r = controller.Commit(bundle);
        if (!r.ok) {
            result.Set("ok", false);
            result.Set("error", "could not install the floor rules: " + r.error);
            return result;
        }
    }

    std::uint64_t installed = 0;
    BundleId bundle = controller.OpenBundle();
    std::size_t staged = 0;
    std::string staging_error;
    for (std::uint64_t i = 0; i < config.rules; ++i) {
        Rule r;
        r.priority = static_cast<std::uint32_t>(1000 + (i % 100000));
        // Deliberately outside the traffic's keyspace: these rules exist to be
        // scanned past, not to be matched.
        r.match = config.keyspace + 1 + i;
        r.mask = ~std::uint64_t{0};
        r.cookie = fn_twice;
        const std::uint32_t table = static_cast<std::uint32_t>(i % config.tables);
        r.action = (table + 1 == config.tables) ? Action::Output : Action::Goto;
        r.next_table = table + 1;
        controller.StageAdd(bundle, table, r, &staging_error);
        ++staged;
        if (staged >= config.bundle_size) {
            const CommitReport commit = controller.Commit(bundle);
            if (!commit.ok) {
                result.Set("ok", false);
                result.Set("error", "rule install rejected: " + commit.error);
                return result;
            }
            installed += staged;
            staged = 0;
            bundle = controller.OpenBundle();
        }
    }
    if (staged > 0) {
        const CommitReport commit = controller.Commit(bundle);
        if (!commit.ok) {
            result.Set("ok", false);
            result.Set("error", "rule install rejected: " + commit.error);
            return result;
        }
        installed += staged;
    } else {
        controller.DiscardBundle(bundle);
    }
    const double install_ms = MillisSince(install_start);

    // --- the traffic, with churn interleaved ---------------------------------
    TrafficConfig traffic;
    traffic.seed = config.seed;
    traffic.keyspace = config.keyspace;

    const std::uint64_t churn_every =
        config.churn_changes == 0 || config.lookups == 0
            ? 0
            : std::max<std::uint64_t>(1, config.lookups / config.churn_bundles);
    const std::uint64_t changes_per_bundle =
        config.churn_bundles == 0 ? 0
                                  : std::max<std::uint64_t>(
                                        1, config.churn_changes / config.churn_bundles);

    std::vector<std::uint64_t> latencies;
    if (config.latency_sample_every > 0 && config.lookups > 0) {
        latencies.reserve(config.lookups / config.latency_sample_every + 1);
    }

    std::uint64_t hits = 0, misses = 0, failed = 0;
    std::uint64_t churn_applied = 0, churn_bundles_committed = 0;
    std::uint64_t churn_counter = 0;
    std::uint64_t sink = 0;

    // One lookup, counted. Returns nothing: the counters are the point.
    const auto do_lookup = [&](std::uint64_t index) {
        const std::uint64_t key = TrafficKey(traffic, 0, index);
        const Datapath::Lookup r = datapath.Run(key, 0);
        if (!r.walk.ok()) {
            ++failed;
        } else if (r.from_cache) {
            ++hits;
        } else {
            ++misses;
        }
        sink += r.walk.output;
    };

    const auto traffic_start = Clock::now();
    for (std::uint64_t n = 0; n < config.lookups;) {
        // Churn arrives at fixed lookup boundaries, not on a clock, so the run
        // is reproducible.
        if (churn_every > 0 && n % churn_every == 0 &&
            churn_applied < config.churn_changes) {
            const BundleId churn = controller.OpenBundle();
            for (std::uint64_t k = 0;
                 k < changes_per_bundle && churn_applied < config.churn_changes; ++k) {
                Rule r;
                // High priority, and aimed at a key the traffic actually asks
                // for, so cached answers for that key go stale.
                r.priority = 900000 + static_cast<std::uint32_t>(churn_counter % 1000);
                r.match = (churn_counter * 7919) % config.keyspace;
                r.mask = ~std::uint64_t{0};
                r.cookie = (churn_counter % 2 == 0) ? fn_plus1 : fn_twice;
                r.action = (config.tables == 1) ? Action::Output : Action::Goto;
                r.next_table = 1;
                controller.StageAdd(churn, 0, r, &staging_error);
                ++churn_counter;
                ++churn_applied;
            }
            const CommitReport commit = controller.Commit(churn);
            if (commit.ok) ++churn_bundles_committed;
        }

        const bool sample =
            config.latency_sample_every > 0 && (n % config.latency_sample_every == 0);
        if (!sample) {
            do_lookup(n);
            ++n;
            continue;
        }

        // A timed run of lookups, reported as nanoseconds each. Timing one
        // would be below the clock's resolution.
        const std::uint64_t batch =
            std::min<std::uint64_t>(config.latency_sample_batch, config.lookups - n);
        const auto before = Clock::now();
        for (std::uint64_t k = 0; k < batch; ++k) do_lookup(n + k);
        const std::uint64_t elapsed = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - before)
                .count());
        latencies.push_back(elapsed / batch);
        n += batch;
    }
    const double traffic_ms = MillisSince(traffic_start);

    // Let any pending background sweep finish before reading the counters, so
    // the report describes a settled system rather than one mid-sweep.
    if (datapath.revalidator() != nullptr) datapath.revalidator()->WaitIdle();

    // --- is the cache telling the truth? -------------------------------------
    // Every cached entry is checked against a full walk. This is the ground
    // checking itself: a result with violations above zero is not to be
    // trusted, whatever its throughput says.
    std::uint64_t violations = 0;
    {
        const Datapath::Snapshot snapshot = datapath.TakeSnapshot();
        for (const PathCache::Entry& entry : snapshot.entries) {
            const Walk truth = pipeline.Run(functions, entry.input, entry.start);
            if (!truth.ok() || truth.output != entry.output) ++violations;
        }
    }

    // --- memory ---------------------------------------------------------------
    // Modelled, not measured: the structures whose size the tunables actually
    // control. Honest about what it counts, which is better than a number from
    // the allocator that includes everything else.
    const Datapath::Snapshot snapshot = datapath.TakeSnapshot();
    const std::uint64_t rule_bytes =
        static_cast<std::uint64_t>(pipeline.RuleCount()) * sizeof(Rule);
    std::uint64_t path_bytes = 0;
    for (const PathCache::Entry& entry : snapshot.entries) {
        path_bytes += entry.path.size() * sizeof(PathStep);
    }
    const std::uint64_t cache_bytes =
        static_cast<std::uint64_t>(snapshot.size) * sizeof(PathCache::Entry) + path_bytes;
    const std::uint64_t memory_bytes = rule_bytes + cache_bytes;

    // --- the summary ------------------------------------------------------------
    const std::uint64_t lookups = hits + misses + failed;

    json::Value traffic_out = json::Value::NewObject();
    traffic_out.Set("lookups", lookups);
    traffic_out.Set("hits", hits);
    traffic_out.Set("misses", misses);
    traffic_out.Set("failed", failed);
    traffic_out.Set("hit_rate", lookups == 0 ? 0.0
                                             : static_cast<double>(hits) /
                                                   static_cast<double>(lookups));
    traffic_out.Set("throughput_per_second",
                    traffic_ms <= 0.0 ? 0.0
                                      : static_cast<double>(lookups) * 1000.0 / traffic_ms);
    traffic_out.Set("ns_per_lookup",
                    lookups == 0 ? 0.0 : traffic_ms * 1e6 / static_cast<double>(lookups));

    std::sort(latencies.begin(), latencies.end());
    json::Value latency = json::Value::NewObject();
    latency.Set("samples", static_cast<std::uint64_t>(latencies.size()));
    latency.Set("sample_batch", config.latency_sample_batch);
    latency.Set("note", "nanoseconds per lookup, averaged within each timed batch");
    latency.Set("p50_ns", Percentile(latencies, 0.50));
    latency.Set("p95_ns", Percentile(latencies, 0.95));
    latency.Set("p99_ns", Percentile(latencies, 0.99));
    latency.Set("max_ns", latencies.empty() ? 0 : latencies.back());

    const CacheStats& cache_stats = snapshot.stats;
    json::Value cache = json::Value::NewObject();
    cache.Set("entries", static_cast<std::uint64_t>(snapshot.size));
    cache.Set("capacity", static_cast<std::uint64_t>(snapshot.capacity));
    cache.Set("inserts", cache_stats.inserts);
    cache.Set("evictions", cache_stats.evictions);
    cache.Set("invalidations", cache_stats.invalidations);

    json::Value control = json::Value::NewObject();
    const Controller::Stats cs = controller.stats();
    control.Set("rules_installed", installed);
    control.Set("rules_total", static_cast<std::uint64_t>(pipeline.RuleCount()));
    control.Set("tables", static_cast<std::uint64_t>(pipeline.TableCount()));
    control.Set("bundles_committed", cs.bundles_committed);
    control.Set("bundles_rejected", cs.bundles_rejected);
    control.Set("changes_applied", cs.changes_applied);
    control.Set("churn_changes_applied", churn_applied);
    control.Set("churn_bundles_committed", churn_bundles_committed);
    control.Set("install_ms", install_ms);

    // Totals first, so the same fields are there whatever the policy: an
    // inline sweep belongs to no thread, and a consumer should not have to
    // know which policy ran to read the numbers.
    const RevalidationReport totals = datapath.totals();
    json::Value revalidation = json::Value::NewObject();
    revalidation.Set("sweeps", datapath.sweeps());
    revalidation.Set("checked", totals.checked);
    revalidation.Set("confirmed", totals.confirmed);
    revalidation.Set("repaired", totals.repaired);
    revalidation.Set("dropped", totals.dropped);
    revalidation.Set("skipped", totals.skipped);
    revalidation.Set("sweep_ms", totals.millis);
    revalidation.Set("marks", static_cast<std::uint64_t>(0));
    revalidation.Set("coalesced", static_cast<std::uint64_t>(0));
    revalidation.Set("passes", static_cast<std::uint64_t>(0));
    revalidation.Set("tables_swept", static_cast<std::uint64_t>(0));
    if (datapath.revalidator() != nullptr) {
        const Revalidator::Stats rs = datapath.revalidator()->stats();
        revalidation.Set("marks", rs.marks);
        revalidation.Set("coalesced", rs.coalesced);
        revalidation.Set("passes", rs.passes);
        revalidation.Set("tables_swept", rs.tables_swept);
    }

    json::Value memory = json::Value::NewObject();
    memory.Set("rule_bytes", rule_bytes);
    memory.Set("cache_bytes", cache_bytes);
    memory.Set("total_bytes", memory_bytes);
    memory.Set("budget_bytes", config.memory_budget_bytes);
    memory.Set("budget_exceeded",
               config.memory_budget_bytes > 0 && memory_bytes > config.memory_budget_bytes);

    result.Set("ok", true);
    result.Set("traffic", std::move(traffic_out));
    result.Set("latency", std::move(latency));
    result.Set("cache", std::move(cache));
    result.Set("control_plane", std::move(control));
    result.Set("revalidation", std::move(revalidation));
    result.Set("memory", std::move(memory));
    result.Set("consistency_violations", violations);
    result.Set("wall_ms", MillisSince(wall_start));
    result.Set("checksum", sink);
    return result;
}

json::Value RunExperimentFromJson(const std::string& text) {
    json::Value parsed;
    std::string error;
    if (!json::Parse(text, &parsed, &error)) {
        json::Value out = json::Value::NewObject();
        out.Set("ok", false);
        out.Set("error", "could not parse the configuration: " + error);
        return out;
    }
    ExperimentConfig config;
    if (!ExperimentConfig::FromJson(parsed, &config, &error)) {
        json::Value out = json::Value::NewObject();
        out.Set("ok", false);
        out.Set("error", error);
        return out;
    }
    return RunExperiment(config);
}

}  // namespace ft
