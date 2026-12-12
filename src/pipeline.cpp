#include "pipeline.h"

#include <algorithm>
#include <fstream>
#include <sstream>

#include "registry.h"  // ParseNumber

namespace ft {

namespace {

std::string Hex(std::uint64_t v) {
    std::ostringstream out;
    out << "0x" << std::hex << v;
    return out.str();
}

}  // namespace

const char* ToString(WalkStatus s) {
    switch (s) {
        case WalkStatus::Ok:              return "Ok";
        case WalkStatus::NoSuchTable:     return "NoSuchTable";
        case WalkStatus::TableMiss:       return "TableMiss";
        case WalkStatus::FunctionFailed:  return "FunctionFailed";
        case WalkStatus::MaxHopsExceeded: return "MaxHopsExceeded";
    }
    return "Unknown";
}

std::string Rule::ToString() const {
    std::ostringstream out;
    out << "rule " << id << " prio=" << priority
        << " match=" << Hex(match) << "/" << Hex(mask)
        << " fn=" << cookie;
    if (action == Action::Goto) {
        out << " goto=" << next_table;
    } else {
        out << " output";
    }
    return out.str();
}

// --- FlowTable --------------------------------------------------------------

RuleId FlowTable::AddRule(Rule rule) {
    rule.id = next_rule_id_++;
    // Keep the vector in lookup order so Lookup is a scan that stops at the
    // first match: priority descending, and for equal priority the older rule
    // first.
    auto pos = std::upper_bound(
        rules_.begin(), rules_.end(), rule, [](const Rule& a, const Rule& b) {
            if (a.priority != b.priority) return a.priority > b.priority;
            return a.id < b.id;
        });
    rules_.insert(pos, rule);
    return rule.id;
}

bool FlowTable::RemoveRule(RuleId id) {
    for (auto it = rules_.begin(); it != rules_.end(); ++it) {
        if (it->id == id) {
            rules_.erase(it);
            return true;
        }
    }
    return false;
}

const Rule* FlowTable::Lookup(std::uint64_t x) const {
    for (const Rule& r : rules_) {
        if (r.Matches(x)) return &r;  // first match is the highest priority one
    }
    return nullptr;
}

// --- Pipeline ---------------------------------------------------------------

FlowTable& Pipeline::EnsureTable(TableId id) {
    auto it = tables_.find(id);
    if (it == tables_.end()) {
        it = tables_.emplace(id, FlowTable(id)).first;
    }
    return it->second;
}

RuleId Pipeline::AddRule(TableId table, Rule rule) {
    const RuleId id = EnsureTable(table).AddRule(rule);
    ++revision_;
    return id;
}

bool Pipeline::RemoveRule(TableId table, RuleId rule) {
    FlowTable* t = Mutable(table);
    if (t == nullptr || !t->RemoveRule(rule)) return false;
    ++revision_;
    return true;
}

const FlowTable* Pipeline::Find(TableId id) const {
    auto it = tables_.find(id);
    return it == tables_.end() ? nullptr : &it->second;
}

FlowTable* Pipeline::Mutable(TableId id) {
    auto it = tables_.find(id);
    return it == tables_.end() ? nullptr : &it->second;
}

bool Pipeline::HasTable(TableId id) const { return Find(id) != nullptr; }

std::vector<TableId> Pipeline::TableIds() const {
    std::vector<TableId> out;
    out.reserve(tables_.size());
    for (const auto& kv : tables_) out.push_back(kv.first);
    return out;  // std::map keeps them sorted
}

std::size_t Pipeline::RuleCount() const {
    std::size_t n = 0;
    for (const auto& kv : tables_) n += kv.second.Size();
    return n;
}

Walk Pipeline::Run(const FunctionTable& functions, std::uint64_t input,
                   TableId start) const {
    Walk walk;
    walk.input = input;

    std::uint64_t value = input;
    TableId table_id = start;

    for (std::size_t hops = 0; hops < kMaxHops; ++hops) {
        walk.stopped_at = table_id;

        const FlowTable* table = Find(table_id);
        if (table == nullptr) {
            walk.status = WalkStatus::NoSuchTable;
            return walk;
        }

        const Rule* rule = table->Lookup(value);
        if (rule == nullptr) {
            walk.status = WalkStatus::TableMiss;
            return walk;
        }

        const Result r = functions.Run(rule->cookie, value);
        if (!r.ok()) {
            walk.status = WalkStatus::FunctionFailed;
            return walk;
        }

        Hop hop;
        hop.table = table_id;
        hop.rule = rule->id;
        hop.cookie = rule->cookie;
        hop.input = value;
        hop.output = r.output;
        hop.has_next = rule->action == Action::Goto;
        hop.next_table = rule->next_table;
        walk.path.push_back(hop);

        value = r.output;

        if (rule->action == Action::Output) {
            walk.status = WalkStatus::Ok;
            walk.output = value;
            return walk;
        }
        table_id = rule->next_table;
    }

    // Ran out of hops: almost certainly a goto cycle.
    walk.status = WalkStatus::MaxHopsExceeded;
    return walk;
}

// --- the external source ------------------------------------------------------

bool ParseRuleLine(const std::string& line, RuleSpec* spec, std::string* error) {
    *spec = RuleSpec();
    bool have_mask = false;
    bool any = false;

    std::istringstream in(line);
    std::string token;
    while (in >> token) {
        if (token[0] == '#') break;  // trailing comment
        const std::size_t eq = token.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 == token.size()) {
            *error = "expected key=value, got '" + token + "'";
            return false;
        }
        const std::string key = token.substr(0, eq);
        const std::string value = token.substr(eq + 1);
        any = true;

        std::uint64_t n = 0;
        if (key == "fn") {
            spec->function_name = value;
            continue;
        }
        if (!ParseNumber(value, &n)) {
            *error = "'" + key + "' needs a number, got '" + value + "'";
            return false;
        }
        if (key == "table") {
            spec->table = static_cast<TableId>(n);
        } else if (key == "prio" || key == "priority") {
            spec->priority = static_cast<std::uint32_t>(n);
        } else if (key == "match") {
            spec->match = n;
        } else if (key == "mask") {
            spec->mask = n;
            have_mask = true;
        } else if (key == "goto") {
            spec->next_table = static_cast<TableId>(n);
            spec->has_goto = true;
        } else {
            *error = "unknown key '" + key + "'";
            return false;
        }
    }

    if (!any) {
        *error = "empty row";
        return false;
    }
    if (spec->function_name.empty()) {
        *error = "row has no 'fn'";
        return false;
    }
    // A match with no mask means an exact match; a mask with no match is a
    // match on zero in those bits, which is legal.
    if (!have_mask && spec->match != 0) {
        spec->mask = ~std::uint64_t{0};
    }
    return true;
}

RuleLoadReport LoadRulesFromFile(const std::string& path,
                                 const FunctionTable& functions,
                                 Pipeline* pipeline) {
    RuleLoadReport report;
    std::ifstream in(path);
    if (!in) {
        report.errors.push_back("cannot open '" + path + "'");
        return report;
    }

    std::string line;
    std::size_t lineno = 0;
    while (std::getline(in, line)) {
        ++lineno;
        const std::size_t first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#') continue;

        ++report.rows_read;
        const std::string where = path + ":" + std::to_string(lineno) + ": ";

        RuleSpec spec;
        std::string error;
        if (!ParseRuleLine(line, &spec, &error)) {
            report.errors.push_back(where + error);
            continue;
        }
        const Cookie cookie = functions.FindByName(spec.function_name);
        if (cookie == kNoCookie) {
            report.errors.push_back(where + "no function named '" +
                                    spec.function_name + "'");
            continue;
        }

        Rule rule;
        rule.priority = spec.priority;
        rule.match = spec.match;
        rule.mask = spec.mask;
        rule.cookie = cookie;
        rule.action = spec.has_goto ? Action::Goto : Action::Output;
        rule.next_table = spec.next_table;
        pipeline->AddRule(spec.table, rule);
        ++report.added;
    }
    return report;
}

}  // namespace ft
