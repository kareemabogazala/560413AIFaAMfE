// A cache of whole pipeline paths, and the revalidator that keeps it honest.
//
// A walk is expensive: every table it passes through is a scan over that
// table's rules in priority order. The result, though, is a pure function of
// the input and the current rules. So the first walk for an input is done in
// full and the answer is kept; a later walk for the same input is one hash
// lookup. That is what the OVS datapath cache does for a packet: the flow
// tables are the truth, the cache is a shortcut past them.
//
// The shortcut is only valid while the rules it depended on stay put. Each
// entry therefore records its path: which rule in which table it used at every
// hop. Install a higher-priority rule in one of those tables and the cached
// answer may now be wrong, because the walk would take a different rule.
//
// The revalidator is what notices. After a rule change it re-walks the
// affected entries, compares the fresh result against the stored one, and
// repairs or drops what no longer agrees. Entries whose path never touched the
// changed table are left alone: the path is the dependency list.
#ifndef CACHE_H
#define CACHE_H

#include <chrono>
#include <condition_variable>
#include <string>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

#include "function_table.h"
#include "pipeline.h"

namespace ft {

// What a cached walk depended on: one rule in one table, per hop.
struct PathStep {
    TableId table = 0;
    RuleId rule = kNoRule;
    bool operator==(const PathStep& o) const {
        return table == o.table && rule == o.rule;
    }
};

struct CacheStats {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t inserts = 0;
    std::uint64_t evictions = 0;     // dropped because the cache was full
    std::uint64_t invalidations = 0; // dropped because a rule changed

    std::uint64_t lookups() const { return hits + misses; }
    double hit_rate() const {
        return lookups() == 0 ? 0.0
                              : static_cast<double>(hits) / static_cast<double>(lookups());
    }
};

// Bounded, LRU. Keyed by the input and the table the walk started in, because
// the same input walked from a different table is a different question.
class PathCache {
  public:
    struct Entry {
        TableId start = 0;
        std::uint64_t input = 0;
        std::uint64_t output = 0;
        std::vector<PathStep> path;  // the hops, and so the dependencies
    };

    explicit PathCache(std::size_t capacity = 1024) : capacity_(capacity) {}

    std::size_t capacity() const { return capacity_; }
    std::size_t Size() const { return index_.size(); }
    const CacheStats& stats() const { return stats_; }
    void ResetStats() { stats_ = CacheStats(); }

    // The revalidator calls this when it drops or repairs an entry, so the
    // count of cache-invalidating changes lives with the other cache stats.
    void NoteInvalidation() { ++stats_.invalidations; }

    // Shrinking evicts the least recently used entries down to the new size.
    void SetCapacity(std::size_t capacity);

    // Counts a hit or a miss, and on a hit makes the entry most recent.
    const Entry* Lookup(TableId start, std::uint64_t input);

    // Looks without counting or reordering: for the revalidator and for tests.
    const Entry* Peek(TableId start, std::uint64_t input) const;

    void Insert(TableId start, std::uint64_t input, std::uint64_t output,
                std::vector<PathStep> path);

    // Replaces an entry's recorded path without touching its output. The
    // revalidator uses this when the answer still agrees: the walk may now run
    // through different rules, and the next sweep has to check against those.
    bool UpdatePath(TableId start, std::uint64_t input, std::vector<PathStep> path);

    bool Erase(TableId start, std::uint64_t input);
    void Clear();

    // Every entry, most recently used first.
    const std::list<Entry>& entries() const { return lru_; }

    // Entries whose path touched this table, most recently used first.
    std::vector<const Entry*> EntriesTouching(TableId table) const;

  private:
    using Key = std::uint64_t;  // start table in the high bits, input below
    static Key MakeKey(TableId start, std::uint64_t input) {
        return (static_cast<Key>(start) << 48) ^ input;
    }
    std::size_t capacity_;
    std::list<Entry> lru_;  // front is most recently used
    std::unordered_map<Key, std::list<Entry>::iterator> index_;
    CacheStats stats_;

    void EvictToCapacity();
};

// --- revalidation -----------------------------------------------------------

struct RevalidationReport {
    std::uint64_t checked = 0;    // entries re-walked
    std::uint64_t confirmed = 0;  // still agree
    std::uint64_t repaired = 0;   // disagreed; the entry was corrected
    std::uint64_t dropped = 0;    // the walk no longer succeeds at all
    std::uint64_t skipped = 0;    // did not touch the changed table
    double millis = 0.0;

    std::uint64_t stale() const { return repaired + dropped; }
};

// When the revalidator runs.
enum class RevalidationPolicy {
    OnChange,    // inline, after every rule change, before the next lookup
    Manual,      // only when Revalidate is called
    Background,  // a thread sweeps the tables that changed, shortly after
};

const char* ToString(RevalidationPolicy p);

class Datapath;

// The background revalidator: one thread, woken by a flag.
//
// A rule change does not sweep. It marks the table dirty and returns, so the
// control path stays fast. The thread wakes on its interval, takes whatever has
// accumulated since it last ran, and sweeps those tables once. A burst of a
// thousand rule changes across three tables therefore costs three sweeps, not a
// thousand: that coalescing is the whole point, and it is how ovs-vswitchd
// keeps rule installation from paying for revalidation.
//
// The price is that the cache is eventually consistent. Between a rule change
// and the next pass, a lookup can be served a stale answer. OnChange pays up
// front to avoid that; Background trades it for throughput.
class Revalidator {
  public:
    struct Stats {
        std::uint64_t wakeups = 0;       // times the thread woke
        std::uint64_t idle_wakeups = 0;  // woke with nothing marked
        std::uint64_t passes = 0;        // times it found work
        std::uint64_t tables_swept = 0;  // table sweeps performed
        std::uint64_t marks = 0;         // rule changes that marked a table
        std::uint64_t coalesced = 0;     // marks that joined a pending mark
        std::uint64_t checked = 0;
        std::uint64_t confirmed = 0;
        std::uint64_t repaired = 0;
        std::uint64_t dropped = 0;
        std::uint64_t skipped = 0;
        std::size_t pending = 0;  // tables marked and not yet swept
    };

    Revalidator(Datapath* datapath, std::chrono::milliseconds interval);
    ~Revalidator();

    Revalidator(const Revalidator&) = delete;
    Revalidator& operator=(const Revalidator&) = delete;

    void Start();
    void Stop();  // joins; safe to call twice
    bool running() const;

    std::chrono::milliseconds interval() const { return interval_; }
    void SetInterval(std::chrono::milliseconds interval);

    // Marks a table as needing a sweep. Cheap: a set insert, no wakeup, so a
    // burst of changes accumulates into one sweep on the next interval.
    void MarkDirty(TableId table);

    // Marks every cached entry, whatever table it used.
    void MarkAll();

    // Wakes the thread now instead of waiting out the interval.
    void Wake();

    // Blocks until nothing is pending and no sweep is in flight. For tests and
    // for anyone who needs the cache consistent before reading it.
    void WaitIdle();

    Stats stats() const;

  private:
    void Loop();

    Datapath* datapath_;
    std::chrono::milliseconds interval_;

    mutable std::mutex mu_;
    std::condition_variable work_;  // "there is something to sweep"
    std::condition_variable idle_;  // "nothing pending, nothing in flight"
    std::set<TableId> dirty_;
    bool all_dirty_ = false;
    bool sweeping_ = false;
    bool woken_ = false;
    bool stop_ = false;
    bool running_ = false;
    std::thread thread_;
    Stats stats_;
};

// The thing the outside world talks to: a function table, a pipeline over it,
// and a cache in front. Rule changes go through here so the revalidator can
// run at the right moment.
class Datapath {
  public:
    Datapath(FunctionTable* functions, Pipeline* pipeline,
             std::size_t cache_capacity = 1024)
        : functions_(functions), pipeline_(pipeline), cache_(cache_capacity) {}

    // Direct access to the cache. Single-threaded callers only: with the
    // background revalidator running, use Snapshot instead.
    PathCache& cache() { return cache_; }
    const PathCache& cache() const { return cache_; }

    // A consistent copy of what the cache holds, taken under the lock, so it
    // can be printed while the revalidator thread is running.
    struct Snapshot {
        std::size_t size = 0;
        std::size_t capacity = 0;
        CacheStats stats;
        std::vector<PathCache::Entry> entries;
    };
    Snapshot TakeSnapshot() const;

    RevalidationPolicy policy() const;

    // Switching to Background starts the thread; switching away stops it and
    // sweeps what was still pending, so no staleness is left behind.
    void SetPolicy(RevalidationPolicy p);

    // The interval the background thread sleeps between passes.
    void SetRevalidationInterval(std::chrono::milliseconds interval);

    // nullptr unless the policy is Background.
    Revalidator* revalidator() { return revalidator_.get(); }
    const Revalidator* revalidator() const { return revalidator_.get(); }

    bool caching() const { return caching_; }
    void SetCaching(bool on);

    struct Lookup {
        Walk walk;
        bool from_cache = false;
    };

    // A cache hit returns the stored output without walking. A miss walks the
    // pipeline and, if the walk succeeded, caches the path.
    Lookup Run(std::uint64_t input, TableId start = 0);

    // Rule changes. Under OnChange these revalidate the entries that depended
    // on the table, and the report says what they found.
    RuleId AddRule(TableId table, Rule rule, RevalidationReport* report = nullptr);
    bool RemoveRule(TableId table, RuleId rule, RevalidationReport* report = nullptr);

    // --- bundles ---------------------------------------------------------
    //
    // A group of changes applied together. The lock is taken once for the
    // whole group, so a lookup sees the state before the bundle or the state
    // after it, never a state in between. Every change is validated first and
    // the bundle is rejected as a whole if any of them cannot be applied, so
    // there is nothing to roll back.
    struct Change {
        enum class Kind { Add, Delete };
        Kind kind = Kind::Add;
        TableId table = 0;
        Rule rule;             // Add: the rule to install
        RuleId rule_id = kNoRule;  // Delete: which rule to remove
    };

    struct BundleResult {
        bool ok = false;
        std::string error;             // why it was rejected, if it was
        std::size_t applied = 0;
        std::vector<RuleId> added;     // ids of the added rules, in order
        std::vector<TableId> tables;   // tables the bundle touched, sorted
        RevalidationReport sweep;      // what an inline sweep found
        bool swept_inline = false;
    };

    // Applies every change or none of them. Whatever the policy, the bundle
    // costs one revalidation pass over the tables it touched, not one per
    // change.
    BundleResult ApplyBundle(const std::vector<Change>& changes);

    // Re-walks cached entries and repairs or drops what no longer agrees. With
    // a table, only entries whose path touched it; without, every entry.
    RevalidationReport Revalidate();
    RevalidationReport RevalidateTable(TableId table);

    const RevalidationReport& last_report() const { return last_report_; }
    std::uint64_t sweeps() const { return sweeps_; }

    // Everything every sweep has found, whatever the policy. The background
    // thread keeps its own stats, but an inline sweep belongs to nobody, so
    // the totals live here.
    RevalidationReport totals() const;

  private:
    friend class Revalidator;

    RevalidationReport RevalidateImpl(bool all, TableId table);

    // Called with the lock held, after a rule change: does whatever the policy
    // asks for. Returns what an inline sweep found, or an empty report.
    RevalidationReport NoteChangeLocked(TableId table);

    FunctionTable* functions_;
    Pipeline* pipeline_;
    PathCache cache_;
    RevalidationPolicy policy_ = RevalidationPolicy::OnChange;
    bool caching_ = true;
    RevalidationReport last_report_;
    RevalidationReport totals_;
    std::uint64_t sweeps_ = 0;

    // Guards everything above. The background revalidator walks the pipeline
    // and rewrites cache entries from its own thread, so lookups and rule
    // changes cannot run unsynchronised alongside it.
    mutable std::mutex mu_;
    std::chrono::milliseconds interval_{20};  // used when Background starts
    std::unique_ptr<Revalidator> revalidator_;
};

// The path of a walk, as the cache stores it.
std::vector<PathStep> PathOf(const Walk& walk);

}  // namespace ft

#endif  // CACHE_H
