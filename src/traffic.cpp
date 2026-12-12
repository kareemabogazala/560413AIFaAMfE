#include "traffic.h"

#include <chrono>

namespace ft {
namespace {

// splitmix64, so a thread's key sequence is a pure function of the seed, the
// thread index and the lookup number: reproducible without any shared state
// between the threads.
std::uint64_t Mix(std::uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

}  // namespace

std::uint64_t TrafficKey(const TrafficConfig& config, std::size_t thread,
                         std::uint64_t index) {
    const std::uint64_t keyspace = config.keyspace == 0 ? 1 : config.keyspace;
    // The seed is mixed first and the index added, not xor-ed in. Xor-ing the
    // index with the seed makes two seeds permutations of one another: over a
    // run of indices, seed 1 and seed 2 draw the same multiset of keys in a
    // different order, so a checksum cannot tell them apart. Adding after the
    // mix gives each seed its own unrelated stream.
    const std::uint64_t stream =
        Mix(config.seed ^ (static_cast<std::uint64_t>(thread + 1) * 0x9e3779b97f4a7c15ull));
    return Mix(stream + index) % keyspace;
}

void TrafficSource::Start() {
    if (running_.load()) return;
    stop_.store(false);
    running_.store(true);
    started_ = std::chrono::steady_clock::now();
    const std::size_t count = config_.threads == 0 ? 1 : config_.threads;
    for (std::size_t i = 0; i < count; ++i) {
        threads_.emplace_back(&TrafficSource::Worker, this, i);
    }
}

void TrafficSource::Stop() {
    if (!running_.load() && threads_.empty()) return;
    stop_.store(true);
    for (std::thread& t : threads_) {
        if (t.joinable()) t.join();
    }
    threads_.clear();
    if (running_.exchange(false)) {
        millis_.store(std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - started_)
                          .count());
    }
}

void TrafficSource::Worker(std::size_t index) {
    const std::uint64_t limit = config_.lookups_per_thread;
    for (std::uint64_t n = 0; !stop_.load(); ++n) {
        if (limit != 0 && n >= limit) break;
        const std::uint64_t key = TrafficKey(config_, index, n);
        const Datapath::Lookup r = datapath_->Run(key, config_.start_table);
        lookups_.fetch_add(1, std::memory_order_relaxed);
        if (!r.walk.ok()) {
            failed_.fetch_add(1, std::memory_order_relaxed);
        } else if (r.from_cache) {
            hits_.fetch_add(1, std::memory_order_relaxed);
        } else {
            misses_.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

TrafficStats TrafficSource::RunToCompletion() {
    Start();
    // Wait for the workers to finish their quota rather than stopping them.
    for (std::thread& t : threads_) {
        if (t.joinable()) t.join();
    }
    threads_.clear();
    if (running_.exchange(false)) {
        millis_.store(std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - started_)
                          .count());
    }
    return stats();
}

TrafficStats TrafficSource::stats() const {
    TrafficStats s;
    s.lookups = lookups_.load();
    s.hits = hits_.load();
    s.misses = misses_.load();
    s.failed = failed_.load();
    s.millis = running_.load()
                   ? std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - started_)
                         .count()
                   : millis_.load();
    return s;
}

}  // namespace ft
