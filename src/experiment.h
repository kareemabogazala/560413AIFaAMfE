// One experiment: a configuration in, a measured result out.
//
// This is the machine interface to the simulator. Everything the interactive
// command loop does by hand -- build tables, install rules, run traffic, change
// rules underneath it, read the counters -- happens here in one call, driven by
// a JSON configuration and reported as a JSON summary. An agent proposes a
// configuration, this runs it, and the agent reads the numbers.
//
// It is deterministic on purpose. The traffic runs on the calling thread and
// the churn is applied at fixed lookup boundaries, not on a timer, so the same
// configuration gives the same counts every time on any machine. Only the
// timing fields vary. A loop that compares two configurations needs that:
// otherwise a difference in the numbers might be a difference in the machine.
#ifndef EXPERIMENT_H
#define EXPERIMENT_H

#include <cstddef>
#include <cstdint>
#include <string>

#include "json.h"

namespace ft {

struct ExperimentConfig {
    // --- workload --------------------------------------------------------
    std::uint64_t seed = 1;
    // Distinct keys the traffic draws from. Against a fixed lookup count this
    // is the reuse knob, and so the knob that decides the hit rate.
    std::uint64_t keyspace = 1000;
    std::uint64_t lookups = 100000;

    // --- the system being modelled ---------------------------------------
    std::uint64_t rules = 1000;   // exact-match rules, spread over the tables
    std::uint32_t tables = 1;     // pipeline depth: each table gotos the next
    // Latency sampling. The steady clock ticks at about 42 ns on this machine,
    // which is several times what a cache hit costs, so timing one lookup
    // reports either 0 or one tick and nothing in between. Each sample
    // therefore times a run of latency_sample_batch lookups and divides, which
    // measures below the clock's resolution at the cost of hiding variance
    // inside a batch.
    std::uint64_t latency_sample_every = 64;  // 0 disables latency sampling
    std::uint64_t latency_sample_batch = 16;

    // --- tunables the agent proposes --------------------------------------
    std::uint64_t cache_capacity = 1024;
    std::string policy = "onchange";  // onchange | manual | background
    std::uint64_t interval_ms = 20;   // background only
    std::uint64_t bundle_size = 1;    // changes per bundle when installing

    // --- churn: rule changes while the traffic runs ------------------------
    // Churn rules are aimed at the traffic's own keyspace, so they invalidate
    // cached answers and make the revalidator do real work.
    std::uint64_t churn_changes = 0;
    std::uint64_t churn_bundles = 1;  // spread the changes over this many bundles

    // --- budget ------------------------------------------------------------
    std::uint64_t memory_budget_bytes = 0;  // 0 means no budget

    // Reads a config, filling in defaults for anything absent. Returns false
    // and sets *error on a value that cannot be used.
    static bool FromJson(const json::Value& value, ExperimentConfig* out,
                         std::string* error);
    json::Value ToJson() const;
};

// Runs one experiment and returns its summary. On a configuration that cannot
// run, the summary carries "ok": false and an "error".
json::Value RunExperiment(const ExperimentConfig& config);

// Parses, runs, reports. The whole machine interface in one call.
json::Value RunExperimentFromJson(const std::string& text);

}  // namespace ft

#endif  // EXPERIMENT_H
