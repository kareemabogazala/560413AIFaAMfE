// A traffic source: lookups against the datapath, from their own threads,
// while the control plane changes rules underneath them.
//
// The point is not to generate load for its own sake. It is to be able to ask
// what happens to the data plane during control-plane churn: does throughput
// hold up, does the hit rate collapse, and for how long after a change is a
// stale answer served. Comparing two configurations only means something if
// both saw the same traffic, so the key sequence is derived from a seed and is
// reproducible: the same seed gives the same keys in the same order, per
// thread, however fast the machine runs.
#ifndef TRAFFIC_H
#define TRAFFIC_H

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include "cache.h"
#include "pipeline.h"

namespace ft {

struct TrafficConfig {
    std::uint64_t seed = 1;
    // How many distinct keys the traffic draws from. Small keyspace, high
    // reuse, high hit rate; large keyspace, the opposite. This is the knob
    // that decides whether the cache is worth anything.
    std::uint64_t keyspace = 1000;
    std::size_t threads = 1;
    TableId start_table = 0;
    // Stop after this many lookups per thread; 0 means run until stopped.
    std::uint64_t lookups_per_thread = 0;
};

struct TrafficStats {
    std::uint64_t lookups = 0;
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t failed = 0;  // the walk found no answer
    double millis = 0.0;

    double hit_rate() const {
        return lookups == 0 ? 0.0 : static_cast<double>(hits) / static_cast<double>(lookups);
    }
    double per_second() const {
        return millis <= 0.0 ? 0.0 : static_cast<double>(lookups) * 1000.0 / millis;
    }
    double ns_per_lookup() const {
        return lookups == 0 ? 0.0 : millis * 1e6 / static_cast<double>(lookups);
    }
};

// The key a given thread asks for on its nth lookup. Deterministic, and public
// so a test can replay the same sequence without running any threads.
std::uint64_t TrafficKey(const TrafficConfig& config, std::size_t thread,
                         std::uint64_t index);

class TrafficSource {
  public:
    TrafficSource(Datapath* datapath, TrafficConfig config)
        : datapath_(datapath), config_(config) {}
    ~TrafficSource() { Stop(); }

    TrafficSource(const TrafficSource&) = delete;
    TrafficSource& operator=(const TrafficSource&) = delete;

    const TrafficConfig& config() const { return config_; }

    void Start();
    void Stop();  // joins; safe to call twice
    bool running() const { return running_.load(); }

    // Runs the configured number of lookups on this thread and returns.
    TrafficStats RunToCompletion();

    TrafficStats stats() const;

  private:
    void Worker(std::size_t index);

    Datapath* datapath_;
    TrafficConfig config_;
    std::vector<std::thread> threads_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> lookups_{0};
    std::atomic<std::uint64_t> hits_{0};
    std::atomic<std::uint64_t> misses_{0};
    std::atomic<std::uint64_t> failed_{0};
    std::chrono::steady_clock::time_point started_;
    std::atomic<double> millis_{0.0};
};

}  // namespace ft

#endif  // TRAFFIC_H
