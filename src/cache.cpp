#include "cache.h"

#include <chrono>
#include <utility>

namespace ft {

const char* ToString(RevalidationPolicy p) {
    switch (p) {
        case RevalidationPolicy::OnChange:   return "onchange";
        case RevalidationPolicy::Manual:     return "manual";
        case RevalidationPolicy::Background: return "background";
    }
    return "unknown";
}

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
    std::lock_guard<std::mutex> lock(mu_);
    caching_ = on;
    if (!on) cache_.Clear();
}

Datapath::Snapshot Datapath::TakeSnapshot() const {
    std::lock_guard<std::mutex> lock(mu_);
    Snapshot snap;
    snap.size = cache_.Size();
    snap.capacity = cache_.capacity();
    snap.stats = cache_.stats();
    snap.entries.assign(cache_.entries().begin(), cache_.entries().end());
    return snap;
}

RevalidationPolicy Datapath::policy() const {
    std::lock_guard<std::mutex> lock(mu_);
    return policy_;
}

void Datapath::SetPolicy(RevalidationPolicy p) {
    RevalidationPolicy previous;
    {
        std::lock_guard<std::mutex> lock(mu_);
        previous = policy_;
        policy_ = p;
    }
    if (previous == p) return;

    if (p == RevalidationPolicy::Background) {
        std::chrono::milliseconds interval;
        {
            std::lock_guard<std::mutex> lock(mu_);
            interval = interval_;
        }
        if (!revalidator_) {
            revalidator_ = std::unique_ptr<Revalidator>(new Revalidator(this, interval));
        }
        revalidator_->SetInterval(interval);
        revalidator_->Start();
        return;
    }

    // Leaving Background: stop the thread, then sweep whatever it had not got
    // to, so switching policies does not strand a stale entry.
    if (revalidator_) {
        const bool had_pending = revalidator_->stats().pending > 0;
        revalidator_->Stop();
        revalidator_.reset();
        if (had_pending) Revalidate();
    }
}

void Datapath::SetRevalidationInterval(std::chrono::milliseconds interval) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        interval_ = interval;
    }
    if (revalidator_) revalidator_->SetInterval(interval);
}

Datapath::Lookup Datapath::Run(std::uint64_t input, TableId start) {
    std::lock_guard<std::mutex> lock(mu_);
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
    std::lock_guard<std::mutex> lock(mu_);
    const RuleId id = pipeline_->AddRule(table, rule);
    const RevalidationReport r = NoteChangeLocked(table);
    if (report != nullptr) *report = r;
    return id;
}

bool Datapath::RemoveRule(TableId table, RuleId rule, RevalidationReport* report) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!pipeline_->RemoveRule(table, rule)) return false;
    const RevalidationReport r = NoteChangeLocked(table);
    if (report != nullptr) *report = r;
    return true;
}

// A rule change only affects inputs that walked through that table, so that is
// all any policy looks at. OnChange sweeps here and now; Background just raises
// the flag and lets the thread accumulate it; Manual does nothing.
RevalidationReport Datapath::NoteChangeLocked(TableId table) {
    switch (policy_) {
        case RevalidationPolicy::OnChange:
            return RevalidateImpl(false, table);
        case RevalidationPolicy::Background:
            if (revalidator_) revalidator_->MarkDirty(table);
            return RevalidationReport();
        case RevalidationPolicy::Manual:
            break;
    }
    return RevalidationReport();
}

Datapath::BundleResult Datapath::ApplyBundle(const std::vector<Change>& changes) {
    BundleResult result;
    std::lock_guard<std::mutex> lock(mu_);

    if (changes.empty()) {
        result.ok = true;
        return result;
    }

    // Validate everything before touching anything. Nothing below this point
    // can fail, which is why no rollback is needed: traffic holding the lock
    // out never sees a partial bundle, and neither does a later reader.
    for (std::size_t i = 0; i < changes.size(); ++i) {
        const Change& c = changes[i];
        const std::string where = "change " + std::to_string(i) + ": ";
        if (c.kind == Change::Kind::Add) {
            if (!functions_->Contains(c.rule.cookie)) {
                result.error = where + "no function with cookie " +
                               std::to_string(c.rule.cookie);
                return result;
            }
        } else {
            const FlowTable* table = pipeline_->Find(c.table);
            if (table == nullptr) {
                result.error = where + "no table " + std::to_string(c.table);
                return result;
            }
            bool found = false;
            for (const Rule& r : table->rules()) {
                if (r.id == c.rule_id) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                result.error = where + "no rule " + std::to_string(c.rule_id) +
                               " in table " + std::to_string(c.table);
                return result;
            }
        }
    }

    std::set<TableId> touched;
    for (const Change& c : changes) {
        if (c.kind == Change::Kind::Add) {
            result.added.push_back(pipeline_->AddRule(c.table, c.rule));
        } else {
            pipeline_->RemoveRule(c.table, c.rule_id);
        }
        touched.insert(c.table);
        ++result.applied;
    }
    result.tables.assign(touched.begin(), touched.end());

    // One pass for the bundle, whatever its size. Inline it sweeps each
    // touched table once; in the background it is one mark per table, which
    // the next pass picks up together.
    switch (policy_) {
        case RevalidationPolicy::OnChange:
            for (const TableId table : touched) {
                const RevalidationReport r = RevalidateImpl(false, table);
                result.sweep.checked += r.checked;
                result.sweep.confirmed += r.confirmed;
                result.sweep.repaired += r.repaired;
                result.sweep.dropped += r.dropped;
                result.sweep.skipped += r.skipped;
                result.sweep.millis += r.millis;
            }
            result.swept_inline = true;
            break;
        case RevalidationPolicy::Background:
            if (revalidator_ != nullptr) {
                for (const TableId table : touched) revalidator_->MarkDirty(table);
            }
            break;
        case RevalidationPolicy::Manual:
            break;
    }

    result.ok = true;
    return result;
}

RevalidationReport Datapath::Revalidate() {
    std::lock_guard<std::mutex> lock(mu_);
    return RevalidateImpl(true, 0);
}

RevalidationReport Datapath::RevalidateTable(TableId table) {
    std::lock_guard<std::mutex> lock(mu_);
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
    totals_.checked += report.checked;
    totals_.confirmed += report.confirmed;
    totals_.repaired += report.repaired;
    totals_.dropped += report.dropped;
    totals_.skipped += report.skipped;
    totals_.millis += report.millis;
    return report;
}

RevalidationReport Datapath::totals() const {
    std::lock_guard<std::mutex> lock(mu_);
    return totals_;
}

// --- Revalidator: the background thread -------------------------------------

Revalidator::Revalidator(Datapath* datapath, std::chrono::milliseconds interval)
    : datapath_(datapath), interval_(interval) {}

Revalidator::~Revalidator() { Stop(); }

void Revalidator::Start() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (running_) return;
        stop_ = false;
        running_ = true;
    }
    thread_ = std::thread(&Revalidator::Loop, this);
}

void Revalidator::Stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return;
        stop_ = true;
    }
    work_.notify_all();
    idle_.notify_all();
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lock(mu_);
    running_ = false;
}

bool Revalidator::running() const {
    std::lock_guard<std::mutex> lock(mu_);
    return running_;
}

void Revalidator::SetInterval(std::chrono::milliseconds interval) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        interval_ = interval;
    }
    work_.notify_all();  // re-enter the wait with the new interval
}

void Revalidator::MarkDirty(TableId table) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        ++stats_.marks;
        // Already pending: this change joins the sweep that has not run yet.
        // That is the accumulation -- a burst of changes to one table still
        // costs one sweep.
        if (all_dirty_ || dirty_.count(table) > 0) {
            ++stats_.coalesced;
        } else {
            dirty_.insert(table);
        }
    }
    // Deliberately no notify. The thread wakes on its own interval and sweeps
    // whatever has piled up, which is what makes a burst of changes cost one
    // sweep instead of one each. Waking here would undo that. Anyone who needs
    // the sweep sooner calls Wake or WaitIdle.
}

void Revalidator::MarkAll() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        ++stats_.marks;
        if (all_dirty_) ++stats_.coalesced;
        all_dirty_ = true;
        dirty_.clear();
    }
    // No notify, for the same reason as MarkDirty.
}

void Revalidator::Wake() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        woken_ = true;
    }
    work_.notify_one();
}

void Revalidator::WaitIdle() {
    std::unique_lock<std::mutex> lock(mu_);
    while (!stop_ && (sweeping_ || all_dirty_ || !dirty_.empty())) {
        // Do not wait out the interval: there is work pending and someone is
        // waiting for it, so wake the thread now.
        woken_ = true;
        work_.notify_one();
        idle_.wait(lock);
    }
}

Revalidator::Stats Revalidator::stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    Stats out = stats_;
    out.pending = dirty_.size() + (all_dirty_ ? 1 : 0);
    return out;
}

void Revalidator::Loop() {
    std::unique_lock<std::mutex> lock(mu_);
    while (!stop_) {
        // Wait out the interval. A pending flag is deliberately NOT part of the
        // predicate: if it were, the thread would wake on the first change and
        // sweep once per change, which is what this design exists to avoid. The
        // interval paces the sweeps, so everything marked during one interval
        // is swept together. Stop and Wake are the only things that cut it
        // short.
        work_.wait_for(lock, interval_, [this] { return stop_ || woken_; });
        if (stop_) break;

        ++stats_.wakeups;
        woken_ = false;

        if (!all_dirty_ && dirty_.empty()) {
            ++stats_.idle_wakeups;
            idle_.notify_all();
            continue;
        }

        // Take everything that accumulated since the last pass and clear it, so
        // changes arriving during the sweep are picked up by the next one
        // rather than lost.
        std::set<TableId> tables;
        tables.swap(dirty_);
        const bool all = all_dirty_;
        all_dirty_ = false;
        sweeping_ = true;
        ++stats_.passes;

        // The sweep takes the datapath's lock, so this one must be released
        // first: rule changes take the datapath lock and then this one, and
        // holding both in the other order would deadlock.
        lock.unlock();

        Stats batch;
        if (all) {
            const RevalidationReport r = datapath_->Revalidate();
            ++batch.tables_swept;
            batch.checked += r.checked;
            batch.confirmed += r.confirmed;
            batch.repaired += r.repaired;
            batch.dropped += r.dropped;
            batch.skipped += r.skipped;
        } else {
            for (const TableId table : tables) {
                const RevalidationReport r = datapath_->RevalidateTable(table);
                ++batch.tables_swept;
                batch.checked += r.checked;
                batch.confirmed += r.confirmed;
                batch.repaired += r.repaired;
                batch.dropped += r.dropped;
                batch.skipped += r.skipped;
            }
        }

        lock.lock();
        stats_.tables_swept += batch.tables_swept;
        stats_.checked += batch.checked;
        stats_.confirmed += batch.confirmed;
        stats_.repaired += batch.repaired;
        stats_.dropped += batch.dropped;
        stats_.skipped += batch.skipped;
        sweeping_ = false;
        idle_.notify_all();
    }
    sweeping_ = false;
    idle_.notify_all();
}

}  // namespace ft
