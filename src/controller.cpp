#include "controller.h"

#include <algorithm>
#include <chrono>

namespace ft {

Controller::Controller(Datapath* datapath, FunctionTable* functions,
                       Pipeline* pipeline, std::string name)
    : datapath_(datapath),
      functions_(functions),
      pipeline_(pipeline),
      name_(std::move(name)) {}

void Controller::Init(const Context& context) {
    context_ = context;
    datapath_->cache().SetCapacity(context.cache_capacity);
    datapath_->SetCaching(context.caching);
    datapath_->SetRevalidationInterval(context.interval);
    datapath_->SetPolicy(context.policy);
}

BundleId Controller::OpenBundle() {
    const BundleId id = next_bundle_++;
    bundles_[id];  // an open bundle with nothing staged yet
    ++stats_.bundles_opened;
    return id;
}

bool Controller::IsOpen(BundleId bundle) const {
    return bundles_.find(bundle) != bundles_.end();
}

std::vector<BundleId> Controller::OpenBundles() const {
    std::vector<BundleId> out;
    out.reserve(bundles_.size());
    for (const auto& kv : bundles_) out.push_back(kv.first);
    return out;
}

std::size_t Controller::StagedCount(BundleId bundle) const {
    auto it = bundles_.find(bundle);
    return it == bundles_.end() ? 0 : it->second.size();
}

std::vector<Datapath::Change> Controller::Staged(BundleId bundle) const {
    auto it = bundles_.find(bundle);
    return it == bundles_.end() ? std::vector<Datapath::Change>() : it->second;
}

bool Controller::StageAdd(BundleId bundle, TableId table, const Rule& rule,
                          std::string* error) {
    auto it = bundles_.find(bundle);
    if (it == bundles_.end()) {
        *error = "no open bundle " + std::to_string(bundle);
        return false;
    }
    // Catch a bad function here rather than at commit: a controller that
    // stages nonsense should hear about it while it can still fix the bundle.
    if (!functions_->Contains(rule.cookie)) {
        *error = "no function with cookie " + std::to_string(rule.cookie);
        return false;
    }
    Datapath::Change change;
    change.kind = Datapath::Change::Kind::Add;
    change.table = table;
    change.rule = rule;
    it->second.push_back(change);
    ++stats_.changes_staged;
    return true;
}

bool Controller::StageAddByName(BundleId bundle, TableId table,
                                std::uint32_t priority, std::uint64_t match,
                                std::uint64_t mask, const std::string& function,
                                bool has_goto, TableId next_table,
                                std::string* error) {
    const Cookie cookie = functions_->FindByName(function);
    if (cookie == kNoCookie) {
        *error = "no function named '" + function + "'";
        return false;
    }
    Rule rule;
    rule.priority = priority;
    rule.match = match;
    rule.mask = mask;
    rule.cookie = cookie;
    rule.action = has_goto ? Action::Goto : Action::Output;
    rule.next_table = next_table;
    return StageAdd(bundle, table, rule, error);
}

bool Controller::StageDelete(BundleId bundle, TableId table, RuleId rule,
                             std::string* error) {
    auto it = bundles_.find(bundle);
    if (it == bundles_.end()) {
        *error = "no open bundle " + std::to_string(bundle);
        return false;
    }
    Datapath::Change change;
    change.kind = Datapath::Change::Kind::Delete;
    change.table = table;
    change.rule_id = rule;
    it->second.push_back(change);
    ++stats_.changes_staged;
    return true;
}

bool Controller::DiscardBundle(BundleId bundle) {
    auto it = bundles_.find(bundle);
    if (it == bundles_.end()) return false;
    bundles_.erase(it);
    ++stats_.bundles_discarded;
    return true;
}

CommitReport Controller::Commit(BundleId bundle) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();

    CommitReport report;
    report.bundle = bundle;

    auto it = bundles_.find(bundle);
    if (it == bundles_.end()) {
        report.error = "no open bundle " + std::to_string(bundle);
        return report;
    }

    const std::vector<Datapath::Change> changes = it->second;
    report.staged = changes.size();

    const Datapath::BundleResult result = datapath_->ApplyBundle(changes);
    report.ok = result.ok;
    report.error = result.error;
    report.applied = result.applied;
    report.added = result.added;
    report.tables = result.tables;
    report.sweep = result.sweep;
    report.swept_inline = result.swept_inline;

    // Committed or rejected, the bundle is closed: a controller that wants to
    // try again stages a new one, rather than retrying a bundle whose changes
    // may no longer make sense against tables that moved on.
    bundles_.erase(it);

    if (result.ok) {
        ++stats_.bundles_committed;
        stats_.changes_applied += result.applied;
        for (const Datapath::Change& c : changes) {
            if (c.kind == Datapath::Change::Kind::Add) {
                ++stats_.rules_added;
            } else {
                ++stats_.rules_deleted;
            }
        }
    } else {
        ++stats_.bundles_rejected;
    }

    report.millis =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return report;
}

CommitReport Controller::AddRule(TableId table, const Rule& rule) {
    const BundleId bundle = OpenBundle();
    std::string error;
    if (!StageAdd(bundle, table, rule, &error)) {
        DiscardBundle(bundle);
        CommitReport report;
        report.bundle = bundle;
        report.error = error;
        return report;
    }
    return Commit(bundle);
}

CommitReport Controller::DeleteRule(TableId table, RuleId rule) {
    const BundleId bundle = OpenBundle();
    std::string error;
    if (!StageDelete(bundle, table, rule, &error)) {
        DiscardBundle(bundle);
        CommitReport report;
        report.bundle = bundle;
        report.error = error;
        return report;
    }
    return Commit(bundle);
}

}  // namespace ft
