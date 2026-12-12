// Flow tables and a pipeline over them.
//
// A rule matches an input with a value and a mask:
//
//     rule matches x  <=>  (x & mask) == (match & mask)
//
// so mask=0xFFFFFFFFFFFFFFFF is an exact match on one value, mask=0 is a
// wildcard that matches everything, and a partial mask covers a whole set of
// inputs. Several rules can match the same input, which is what priority is
// for: the highest priority wins.
//
// A matching rule runs its function and then either hands the result to
// another table, or stops and returns it. That chaining is the pipeline: the
// output of one table is the input of the next. A walk is capped at kMaxHops
// hops, so a table that gotos itself fails loudly instead of hanging.
//
// No cache here, and nothing to revalidate yet: a walk always does the full
// traversal.
#ifndef PIPELINE_H
#define PIPELINE_H

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "function_table.h"

namespace ft {

using TableId = std::uint32_t;
using RuleId = std::uint64_t;
constexpr RuleId kNoRule = 0;

// What a rule does after its function runs.
enum class Action {
    Output,  // stop, the function's result is the pipeline's output
    Goto,    // feed the result into table `next_table`
};

struct Rule {
    RuleId id = kNoRule;
    std::uint32_t priority = 0;
    std::uint64_t match = 0;
    std::uint64_t mask = 0;  // 0 means wildcard: matches every input
    Cookie cookie = kNoCookie;
    Action action = Action::Output;
    TableId next_table = 0;  // only meaningful when action == Goto

    bool Matches(std::uint64_t x) const { return (x & mask) == (match & mask); }

    // "prio=100 match=0x10/0xf0 fn=3 goto=1"
    std::string ToString() const;
};

// One flow table: rules kept in lookup order, highest priority first.
class FlowTable {
  public:
    FlowTable() = default;
    explicit FlowTable(TableId id) : id_(id) {}

    TableId id() const { return id_; }
    std::size_t Size() const { return rules_.size(); }
    const std::vector<Rule>& rules() const { return rules_; }

    // Adds a rule and returns its id. The rule's own id field is ignored.
    RuleId AddRule(Rule rule);

    bool RemoveRule(RuleId id);

    // Highest-priority rule matching x, or nullptr on a table miss. Rules of
    // equal priority that both match are ambiguous in OpenFlow; here the one
    // added first wins, so a walk is at least reproducible.
    const Rule* Lookup(std::uint64_t x) const;

  private:
    TableId id_ = 0;
    RuleId next_rule_id_ = 1;
    std::vector<Rule> rules_;  // sorted: priority desc, then id asc
};

// --- walking the pipeline ---------------------------------------------------

enum class WalkStatus {
    Ok,               // reached an Output action
    NoSuchTable,      // a goto named a table that does not exist
    TableMiss,        // no rule in that table matched the value
    FunctionFailed,   // the rule's cookie is gone from the function table
    MaxHopsExceeded,  // the hop cap tripped; probably a loop
};

const char* ToString(WalkStatus s);

// One step of a walk: which rule in which table turned `input` into `output`.
struct Hop {
    TableId table = 0;
    RuleId rule = kNoRule;
    Cookie cookie = kNoCookie;
    std::uint64_t input = 0;
    std::uint64_t output = 0;
    TableId next_table = 0;
    bool has_next = false;
};

struct Walk {
    WalkStatus status = WalkStatus::TableMiss;
    std::uint64_t input = 0;
    std::uint64_t output = 0;  // meaningful only when status == Ok
    std::vector<Hop> path;
    TableId stopped_at = 0;  // table the walk failed in, on a failure
    bool ok() const { return status == WalkStatus::Ok; }
};

class Pipeline {
  public:
    // A walk may take at most this many hops. Without it, a rule that gotos
    // its own table would loop forever.
    static constexpr std::size_t kMaxHops = 32;

    // Returns the table, creating it if it is not there yet.
    FlowTable& EnsureTable(TableId id);

    // Rule changes go through the pipeline, not the table, so it can tell the
    // cache what moved. Each change bumps the revision and records the table,
    // which is what the revalidator needs to know which cached paths to check.
    RuleId AddRule(TableId table, Rule rule);
    bool RemoveRule(TableId table, RuleId rule);

    std::uint64_t revision() const { return revision_; }

    const FlowTable* Find(TableId id) const;

    // The table if it exists, else nullptr. Unlike EnsureTable this never
    // creates one, so removing a rule from a missing table is an error.
    FlowTable* Mutable(TableId id);
    bool HasTable(TableId id) const;
    std::size_t TableCount() const { return tables_.size(); }
    std::vector<TableId> TableIds() const;  // sorted
    std::size_t RuleCount() const;

    // Walks from `start`: look up the value, run the matched rule's function,
    // follow its action. Pure lookup, no caching.
    Walk Run(const FunctionTable& functions, std::uint64_t input,
             TableId start = 0) const;

  private:
    std::map<TableId, FlowTable> tables_;
    std::uint64_t revision_ = 0;
};

// --- the external source ----------------------------------------------------
//
// One rule per line, key=value pairs, '#' comments. Numbers may be decimal or
// 0x hex. A rule names its function by name, not by cookie, because cookies
// are assigned at load time:
//
//     table=0 prio=100 match=0x10 mask=0xf0 fn=triple goto=1
//     table=0 prio=0   mask=0     fn=passthrough
//
// Keys: table, prio, match, mask, fn, goto. Omitted mask is a wildcard,
// omitted goto means output.
struct RuleSpec {
    TableId table = 0;
    std::uint32_t priority = 0;
    std::uint64_t match = 0;
    std::uint64_t mask = 0;
    std::string function_name;
    bool has_goto = false;
    TableId next_table = 0;
};

bool ParseRuleLine(const std::string& line, RuleSpec* spec, std::string* error);

struct RuleLoadReport {
    std::size_t rows_read = 0;
    std::size_t added = 0;
    std::vector<std::string> errors;  // one per rejected row, with line number
};

// Resolves each row's function name against `functions` and installs the rule.
// A bad row is reported and skipped; the rest still load.
RuleLoadReport LoadRulesFromFile(const std::string& path,
                                 const FunctionTable& functions,
                                 Pipeline* pipeline);

}  // namespace ft

#endif  // PIPELINE_H
