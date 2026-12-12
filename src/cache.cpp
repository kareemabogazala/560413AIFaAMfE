#include "cache.h"

#include <chrono>

namespace ft {

std::vector<PathStep> PathOf(const Walk& walk) {
    std::vector<PathStep> path;
    path.reserve(walk.path.size());
    for (const Hop& h : walk.path) path.push_back(PathStep{h.table, h.rule});
    return path;
}

// --- PathCache --------------------------------------------------------------

void PathCache::SetCapacity(std::size_t capacity) {
    capacity_ = capacity;
    EvictToCapacity();
}

const PathCache::Entry* PathCache::Peek(TableId start, std::uint64_t input) const {
    auto it = index_.find(MakeKey(start, input));
    if (it == index_.end()) return nullptr;
    // The key packs two values, so confirm the entry really is the one asked
    // for rather than a collision.
    if (it->second->start != start || it->second->input != input) return nullptr;
    return &*it->second;
}

const PathCache::Entry* PathCache::Lookup(TableId start, std::uint64_t input) {
    auto it = index_.find(MakeKey(start, input));
    if (it == index_.end() || it->second->start != start || it->second->input != input) {
        ++stats_.misses;
        return nullptr;
    }
    ++stats_.hits;
    lru_.splice(lru_.begin(), lru_, it->second);  // now the most recent
    return &*it->second;
}

void PathCache::Insert(TableId start, std::uint64_t input, std::uint64_t output,
                       std::vector<PathStep> path) {
    if (capacity_ == 0) return;

    const Key key = MakeKey(start, input);
    auto it = index_.find(key);
    if (it != index_.end()) {
        it->second->start = start;
        it->second->input = input;
        it->second->output = output;
        it->second->path = std::move(path);
        lru_.splice(lru_.begin(), lru_, it->second);
        return;
    }

    Entry entry;
    entry.start = start;
    entry.input = input;
    entry.output = output;
    entry.path = std::move(path);
    lru_.push_front(std::move(entry));
    index_[key] = lru_.begin();
    ++stats_.inserts;
    EvictToCapacity();
}

bool PathCache::UpdatePath(TableId start, std::uint64_t input,
                           std::vector<PathStep> path) {
    auto it = index_.find(MakeKey(start, input));
    if (it == index_.end()) return false;
    it->second->path = std::move(path);
    return true;
}

bool PathCache::Erase(TableId start, std::uint64_t input) {
    auto it = index_.find(MakeKey(start, input));
    if (it == index_.end()) return false;
    lru_.erase(it->second);
    index_.erase(it);
    return true;
}

void PathCache::Clear() {
    lru_.clear();
    index_.clear();
}

void PathCache::EvictToCapacity() {
    while (index_.size() > capacity_) {
        const Entry& victim = lru_.back();  // least recently used
        index_.erase(MakeKey(victim.start, victim.input));
        lru_.pop_back();
        ++stats_.evictions;
    }
}

std::vector<const PathCache::Entry*> PathCache::EntriesTouching(TableId table) const {
    std::vector<const Entry*> out;
    for (const Entry& e : lru_) {
        for (const PathStep& step : e.path) {
            if (step.table == table) {
                out.push_back(&e);
                break;
            }
        }
    }
    return out;
}

// --- Datapath ---------------------------------------------------------------

void Datapath::SetCaching(bool on) {
    caching_ = on;
    if (!on) cache_.Clear();
}

Datapath::Lookup Datapath::Run(std::uint64_t input, TableId start) {
    Lookup result;

    if (caching_) {
        if (const PathCache::Entry* hit = cache_.Lookup(start, input)) {
            // The fast path: no tables are scanned and no function runs.
            result.from_cache = true;
            result.walk.status = WalkStatus::Ok;
            result.walk.input = input;
            result.walk.output = hit->output;
            result.walk.stopped_at = start;
            return result;
        }
    }

    result.walk = pipeline_->Run(*functions_, input, start);
    // Only a successful walk is worth keeping: a table miss or a dangling goto
    // is a hole in the rules, and caching it would hide the hole once it is
    // filled.
    if (caching_ && result.walk.ok()) {
        cache_.Insert(start, input, result.walk.output, PathOf(result.walk));
    }
    return result;
}

RuleId Datapath::AddRule(TableId table, Rule rule, RevalidationReport* report) {
    const RuleId id = pipeline_->AddRule(table, rule);
    // A new rule can only change the outcome for inputs that walked through
    // this table, so that is all the revalidator looks at. A higher priority
    // than the rule they used means they now take a different path.
    const RevalidationReport r = policy_ == RevalidationPolicy::OnChange
                                     ? RevalidateTable(table)
                                     : RevalidationReport();
    if (report != nullptr) *report = r;
    return id;
}

bool Datapath::RemoveRule(TableId table, RuleId rule, RevalidationReport* report) {
    if (!pipeline_->RemoveRule(table, rule)) return false;
    const RevalidationReport r = policy_ == RevalidationPolicy::OnChange
                                     ? RevalidateTable(table)
                                     : RevalidationReport();
    if (report != nullptr) *report = r;
    return true;
}

RevalidationReport Datapath::Revalidate() { return RevalidateImpl(true, 0); }

RevalidationReport Datapath::RevalidateTable(TableId table) {
    return RevalidateImpl(false, table);
}

RevalidationReport Datapath::RevalidateImpl(bool all, TableId table) {
    using Clock = std::chrono::steady_clock;
    const auto start_time = Clock::now();

    RevalidationReport report;
    ++sweeps_;

    // Collect what to check first: re-walking can change the cache, and an
    // iterator into it would not survive that.
    struct Target {
        TableId start;
        std::uint64_t input;
        std::uint64_t output;
    };
    std::vector<Target> targets;
    for (const PathCache::Entry& e : cache_.entries()) {
        bool touches = all;
        if (!touches) {
            for (const PathStep& step : e.path) {
                if (step.table == table) {
                    touches = true;
                    break;
                }
            }
        }
        if (touches) {
            targets.push_back(Target{e.start, e.input, e.output});
        } else {
            ++report.skipped;
        }
    }

    for (const Target& t : targets) {
        // The pipeline, not the cache, is the truth: walk it in full.
        const Walk fresh = pipeline_->Run(*functions_, t.input, t.start);
        ++report.checked;

        if (!fresh.ok()) {
            // The input no longer has an answer: its rule went away, or the
            // function behind it did. Drop the entry rather than serve it.
            cache_.Erase(t.start, t.input);
            ++report.dropped;
            cache_.NoteInvalidation();
            continue;
        }
        if (fresh.output != t.output) {
            // The shortcut disagrees with the pipeline. The pipeline wins.
            cache_.Insert(t.start, t.input, fresh.output, PathOf(fresh));
            ++report.repaired;
            cache_.NoteInvalidation();
            continue;
        }
        // Same answer. Only the path is refreshed, because the walk may now
        // run through different rules and the next sweep has to check against
        // those. The stored output is left exactly as it was, so this branch
        // cannot paper over a mismatch the comparison above missed.
        cache_.UpdatePath(t.start, t.input, PathOf(fresh));
        ++report.confirmed;
    }

    report.millis =
        std::chrono::duration<double, std::milli>(Clock::now() - start_time).count();
    last_report_ = report;
    return report;
}

}  // namespace ft
