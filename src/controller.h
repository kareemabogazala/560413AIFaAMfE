// The control plane: a handle through which rules are installed and removed.
//
// Everything below this file is the data plane -- tables, a pipeline, a cache
// and the thread that keeps the cache honest. A Controller is the other side:
// something opens a context, states what it wants the tables to look like, and
// the datapath carries it out. It is the shape an OpenFlow connection has, and
// it exists for three reasons.
//
// One door. Rule changes go through a controller, so there is one place that
// counts them, validates them and decides when the cache is swept.
//
// Bundles. Changes can be staged and committed together. A bundle is applied
// under a single lock, so traffic sees the state before it or the state after
// it and never a state in between, and it costs one revalidation pass however
// many changes it carries. Installing ten thousand rules one at a time asks
// for ten thousand sweeps; the same ten thousand in a bundle asks for one.
//
// All or nothing. Every change in a bundle is checked before any of them is
// applied, and a bundle with one bad change applies none of them. There is no
// rollback because there is nothing to undo.
//
// A single AddRule is a bundle of one, so there is only one code path.
#ifndef CONTROLLER_H
#define CONTROLLER_H

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "cache.h"
#include "function_table.h"
#include "pipeline.h"

namespace ft {

using BundleId = std::uint64_t;
constexpr BundleId kNoBundle = 0;

// What a commit did, or why it did nothing.
struct CommitReport {
    bool ok = false;
    std::string error;
    BundleId bundle = kNoBundle;
    std::size_t staged = 0;
    std::size_t applied = 0;
    std::vector<RuleId> added;    // ids of added rules, in staging order
    std::vector<TableId> tables;  // tables the bundle touched
    bool swept_inline = false;
    RevalidationReport sweep;  // what an inline sweep found
    double millis = 0.0;       // how long the commit took
};

class Controller {
  public:
    struct Stats {
        std::uint64_t bundles_opened = 0;
        std::uint64_t bundles_committed = 0;
        std::uint64_t bundles_discarded = 0;
        std::uint64_t bundles_rejected = 0;
        std::uint64_t changes_staged = 0;
        std::uint64_t changes_applied = 0;
        std::uint64_t rules_added = 0;
        std::uint64_t rules_deleted = 0;
    };

    // The context a controller works in: which datapath it drives, and the
    // function table it resolves rule functions against.
    Controller(Datapath* datapath, FunctionTable* functions,
               Pipeline* pipeline, std::string name = "controller");

    const std::string& name() const { return name_; }
    Stats stats() const { return stats_; }

    // What the tables currently hold, for a controller that wants to look
    // before it changes anything.
    std::size_t RuleCount() const { return pipeline_->RuleCount(); }
    std::vector<TableId> Tables() const { return pipeline_->TableIds(); }

    // --- the context -------------------------------------------------------
    //
    // Settings that belong to the control plane rather than to any one rule.
    // Applied to the datapath as soon as they are set.
    struct Context {
        std::size_t cache_capacity = 1024;
        RevalidationPolicy policy = RevalidationPolicy::OnChange;
        std::chrono::milliseconds interval{20};
        bool caching = true;
    };

    void Init(const Context& context);
    const Context& context() const { return context_; }

    // --- bundles -----------------------------------------------------------

    BundleId OpenBundle();

    // Stages a change. The function may be named or given by cookie; a name
    // that is not in the function table is rejected here, at staging time,
    // rather than at commit.
    bool StageAdd(BundleId bundle, TableId table, const Rule& rule,
                  std::string* error);
    bool StageAddByName(BundleId bundle, TableId table, std::uint32_t priority,
                        std::uint64_t match, std::uint64_t mask,
                        const std::string& function, bool has_goto,
                        TableId next_table, std::string* error);
    bool StageDelete(BundleId bundle, TableId table, RuleId rule,
                     std::string* error);

    std::size_t StagedCount(BundleId bundle) const;
    std::vector<Datapath::Change> Staged(BundleId bundle) const;
    bool IsOpen(BundleId bundle) const;
    std::vector<BundleId> OpenBundles() const;

    // Throws the staged changes away. Nothing was applied, so nothing undone.
    bool DiscardBundle(BundleId bundle);

    // Applies everything staged, or nothing. The bundle is closed either way.
    CommitReport Commit(BundleId bundle);

    // --- single changes ----------------------------------------------------
    //
    // A bundle of one, so there is one path through the code.
    CommitReport AddRule(TableId table, const Rule& rule);
    CommitReport DeleteRule(TableId table, RuleId rule);

  private:
    Datapath* datapath_;
    FunctionTable* functions_;
    Pipeline* pipeline_;
    std::string name_;
    Context context_;
    BundleId next_bundle_ = 1;
    std::map<BundleId, std::vector<Datapath::Change>> bundles_;
    Stats stats_;
};

}  // namespace ft

#endif  // CONTROLLER_H
