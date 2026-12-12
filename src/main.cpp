// Command-driven front end over the function table.
//
// Reads one command per line from stdin, so it works interactively or from a
// piped script. The API is three calls: add, delete, run. Functions come from
// the registry of compiled-in kinds; which of them enter the table, and with
// which parameters, is decided outside the binary -- by the rows `load` reads.
//
//   add <kind> [k=v ...] [name=<label>]   add a function, prints its cookie
//   load <file>                           add every row of an external source
//   del <cookie>                          delete a function
//   run <cookie> <x> [guard]              run f(x); with a guard, only if present
//   list                                  show what is in the table
//   kinds                                 show the registered kinds
//
// On top of that sits the pipeline: flow tables of rules that match an input
// with a value and a mask, run a function, and either output the result or
// hand it to another table.
//
//   rule <k=v ...>                        install a rule
//   rules [table]                         show the rules
//   delrule <table> <rule>                remove a rule
//   tables                                show the tables
//   loadrules <file>                      install every rule of a file
//   walk <x> [table]                      walk the pipeline, printing the path
//
// In front of the pipeline sits a cache of whole paths, and a revalidator that
// re-checks cached answers whenever a rule changes.
//
//   lookup <x> [table]                    cache-aware: a hit skips the walk
//   cache                                 cache contents and counters
//   cache clear | cache size <n>          empty it, or change its capacity
//   caching on | off                      use the cache, or always walk
//   policy onchange | manual              revalidate on every rule change, or not
//   revalidate                            sweep every cached entry now
//
//   help                                  command summary
//   quit                                  exit
//
// Lines that are empty or start with '#' are ignored.
#include <unistd.h>

#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "cache.h"
#include "function_table.h"
#include "pipeline.h"
#include "registry.h"

namespace {

// Decimal or 0x hex, the same syntax the row parsers accept.
bool ParseU64(const std::string& s, std::uint64_t* out) {
    return ft::ParseNumber(s, out);
}

void PrintHelp() {
    std::printf(
        "commands:\n"
        "  add <kind> [k=v ...]        add a function, prints its cookie\n"
        "  load <file>                 add every row of an external source\n"
        "  del <cookie>                delete a function\n"
        "  run <cookie> <x> [guard]    run f(x), optionally only if guard is present\n"
        "  list                        list the table\n"
        "  kinds                       list the registered kinds\n"
        "pipeline:\n"
        "  rule table=<n> prio=<n> match=<n> mask=<n> fn=<name|cookie> [goto=<n>]\n"
        "  rules [table]               list the rules\n"
        "  delrule <table> <rule>      remove a rule\n"
        "  tables                      list the tables\n"
        "  loadrules <file>            install every rule of a file\n"
        "  walk <x> [table]            walk the pipeline from table (default 0)\n"
        "cache:\n"
        "  lookup <x> [table]          cache-aware lookup; a hit skips the walk\n"
        "  cache                       contents and counters\n"
        "  cache clear                 empty it\n"
        "  cache size <n>              set the capacity\n"
        "  caching on|off              use the cache, or always walk\n"
        "  policy onchange|manual      revalidate on every rule change, or not\n"
        "  revalidate                  sweep every cached entry now\n"
        "  help                        this text\n"
        "  quit                        exit\n"
        "numbers may be decimal or 0x hex; mask=0 is a wildcard\n");
}

void PrintKinds(const ft::Registry& registry) {
    for (const std::string& kind : registry.Kinds()) {
        std::printf("  %-10s %s\n", kind.c_str(), registry.HelpFor(kind).c_str());
    }
}

void PrintResult(const ft::Result& r) {
    if (r.ok()) {
        std::printf("ok %llu\n", static_cast<unsigned long long>(r.output));
    } else {
        std::printf("error %s\n", ft::ToString(r.status));
    }
}

void PrintRule(const ft::FunctionTable& table, ft::TableId tid, const ft::Rule& r) {
    std::printf("  table %u %s (%s)\n", tid, r.ToString().c_str(),
                table.NameOf(r.cookie).c_str());
}

// Prints every hop, so a walk can be checked by hand.
void PrintWalk(const ft::FunctionTable& table, const ft::Walk& w) {
    for (const ft::Hop& h : w.path) {
        std::printf("  table %u rule %llu %s: %llu -> %llu%s",
                    h.table, static_cast<unsigned long long>(h.rule),
                    table.NameOf(h.cookie).c_str(),
                    static_cast<unsigned long long>(h.input),
                    static_cast<unsigned long long>(h.output),
                    h.has_next ? "" : " (output)");
        if (h.has_next) std::printf(" goto %u\n", h.next_table);
        else std::printf("\n");
    }
    if (w.ok()) {
        std::printf("ok %llu in %zu hop(s)\n",
                    static_cast<unsigned long long>(w.output), w.path.size());
    } else {
        std::printf("error %s at table %u after %zu hop(s)\n",
                    ft::ToString(w.status), w.stopped_at, w.path.size());
    }
}

void PrintRevalidation(const ft::RevalidationReport& r) {
    if (r.checked == 0 && r.skipped == 0) return;
    std::printf("   revalidated: %llu checked, %llu confirmed, %llu repaired, "
                "%llu dropped, %llu skipped, %.3f ms\n",
                static_cast<unsigned long long>(r.checked),
                static_cast<unsigned long long>(r.confirmed),
                static_cast<unsigned long long>(r.repaired),
                static_cast<unsigned long long>(r.dropped),
                static_cast<unsigned long long>(r.skipped), r.millis);
}

void PrintCache(const ft::Datapath& dp) {
    const ft::PathCache& c = dp.cache();
    const ft::CacheStats& s = c.stats();
    std::printf("cache %s, %zu of %zu entries, policy %s\n",
                dp.caching() ? "on" : "off", c.Size(), c.capacity(),
                dp.policy() == ft::RevalidationPolicy::OnChange ? "onchange" : "manual");
    std::printf("  hits %llu, misses %llu, hit rate %.1f%%\n",
                static_cast<unsigned long long>(s.hits),
                static_cast<unsigned long long>(s.misses), s.hit_rate() * 100.0);
    std::printf("  inserts %llu, evictions %llu, invalidations %llu, sweeps %llu\n",
                static_cast<unsigned long long>(s.inserts),
                static_cast<unsigned long long>(s.evictions),
                static_cast<unsigned long long>(s.invalidations),
                static_cast<unsigned long long>(dp.sweeps()));
    for (const ft::PathCache::Entry& e : c.entries()) {
        std::printf("  %llu from table %u -> %llu via",
                    static_cast<unsigned long long>(e.input), e.start,
                    static_cast<unsigned long long>(e.output));
        for (const ft::PathStep& step : e.path) {
            std::printf(" t%u/r%llu", step.table,
                        static_cast<unsigned long long>(step.rule));
        }
        std::printf("\n");
    }
}

// A rule's fn= may be a function name or a cookie number.
ft::Cookie ResolveFunction(const ft::FunctionTable& table, const std::string& text) {
    const ft::Cookie by_name = table.FindByName(text);
    if (by_name != ft::kNoCookie) return by_name;
    std::uint64_t n = 0;
    if (ParseU64(text, &n) && table.Contains(n)) return static_cast<ft::Cookie>(n);
    return ft::kNoCookie;
}

// Handles one command line. Returns false when asked to quit.
bool Dispatch(const ft::Registry& registry, ft::FunctionTable& table,
              ft::Pipeline& pipeline, ft::Datapath& dp, const std::string& line,
              std::vector<ft::Cookie>& order) {
    std::istringstream in(line);
    std::string cmd;
    if (!(in >> cmd)) return true;  // blank line
    if (cmd[0] == '#') return true;

    if (cmd == "quit" || cmd == "exit") return false;

    if (cmd == "help") {
        PrintHelp();
    } else if (cmd == "kinds") {
        PrintKinds(registry);
    } else if (cmd == "add") {
        // Everything after the command is one row: "translate table_id=7 name=tr7".
        std::string kind, rest, token;
        if (!(in >> kind)) {
            std::printf("error usage: add <kind> [k=v ...]\n");
            return true;
        }
        rest = "kind=" + kind;
        while (in >> token) rest += " " + token;

        ft::FunctionSpec spec;
        std::string error;
        if (!ft::ParseSpecLine(rest, &spec, &error)) {
            std::printf("error %s\n", error.c_str());
            return true;
        }
        const ft::Cookie c = registry.Instantiate(spec, &table, &error);
        if (c == ft::kNoCookie) {
            std::printf("error %s\n", error.c_str());
            return true;
        }
        order.push_back(c);
        std::printf("ok cookie %llu %s\n", static_cast<unsigned long long>(c),
                    table.NameOf(c).c_str());
    } else if (cmd == "load") {
        std::string path;
        if (!(in >> path)) {
            std::printf("error usage: load <file>\n");
            return true;
        }
        const ft::LoadReport report = ft::LoadSpecsFromFile(path, registry, &table);
        for (ft::Cookie c : report.cookies) {
            order.push_back(c);
            std::printf("ok cookie %llu %s\n", static_cast<unsigned long long>(c),
                        table.NameOf(c).c_str());
        }
        for (const std::string& e : report.errors) {
            std::printf("error %s\n", e.c_str());
        }
        std::printf("ok loaded %zu of %zu rows\n", report.added, report.rows_read);
    } else if (cmd == "del" || cmd == "delete") {
        std::string arg;
        std::uint64_t cookie = 0;
        if (!(in >> arg) || !ParseU64(arg, &cookie)) {
            std::printf("error usage: del <cookie>\n");
            return true;
        }
        if (table.Remove(cookie)) {
            std::printf("ok deleted %llu\n", static_cast<unsigned long long>(cookie));
        } else {
            std::printf("error NotFound\n");
        }
    } else if (cmd == "run") {
        std::string a, b, c;
        std::uint64_t cookie = 0, x = 0, guard = ft::kNoCookie;
        if (!(in >> a >> b) || !ParseU64(a, &cookie) || !ParseU64(b, &x)) {
            std::printf("error usage: run <cookie> <x> [guard]\n");
            return true;
        }
        if (in >> c && !ParseU64(c, &guard)) {
            std::printf("error guard must be a cookie\n");
            return true;
        }
        PrintResult(table.RunIfPresent(cookie, guard, x));
    } else if (cmd == "list") {
        std::printf("table size %zu\n", table.Size());
        for (ft::Cookie c : order) {
            if (table.Contains(c)) {
                std::printf("  %llu %s\n", static_cast<unsigned long long>(c),
                            table.NameOf(c).c_str());
            }
        }
    } else if (cmd == "rule") {
        std::string rest, token;
        while (in >> token) rest += (rest.empty() ? "" : " ") + token;

        ft::RuleSpec spec;
        std::string error;
        if (!ft::ParseRuleLine(rest, &spec, &error)) {
            std::printf("error %s\n", error.c_str());
            return true;
        }
        const ft::Cookie cookie = ResolveFunction(table, spec.function_name);
        if (cookie == ft::kNoCookie) {
            std::printf("error no function '%s'\n", spec.function_name.c_str());
            return true;
        }
        ft::Rule rule;
        rule.priority = spec.priority;
        rule.match = spec.match;
        rule.mask = spec.mask;
        rule.cookie = cookie;
        rule.action = spec.has_goto ? ft::Action::Goto : ft::Action::Output;
        rule.next_table = spec.next_table;
        ft::RevalidationReport report;
        const ft::RuleId id = dp.AddRule(spec.table, rule, &report);
        std::printf("ok rule %llu in table %u\n",
                    static_cast<unsigned long long>(id), spec.table);
        PrintRevalidation(report);
    } else if (cmd == "rules") {
        std::string arg;
        if (in >> arg) {
            std::uint64_t tid = 0;
            if (!ParseU64(arg, &tid)) {
                std::printf("error usage: rules [table]\n");
                return true;
            }
            const ft::FlowTable* t = pipeline.Find(static_cast<ft::TableId>(tid));
            if (t == nullptr) {
                std::printf("error NoSuchTable\n");
                return true;
            }
            std::printf("table %u has %zu rule(s)\n", t->id(), t->Size());
            for (const ft::Rule& r : t->rules()) PrintRule(table, t->id(), r);
        } else {
            std::printf("%zu rule(s) in %zu table(s)\n", pipeline.RuleCount(),
                        pipeline.TableCount());
            for (ft::TableId tid : pipeline.TableIds()) {
                for (const ft::Rule& r : pipeline.Find(tid)->rules()) {
                    PrintRule(table, tid, r);
                }
            }
        }
    } else if (cmd == "delrule") {
        std::string a, b;
        std::uint64_t tid = 0, rid = 0;
        if (!(in >> a >> b) || !ParseU64(a, &tid) || !ParseU64(b, &rid)) {
            std::printf("error usage: delrule <table> <rule>\n");
            return true;
        }
        if (!pipeline.HasTable(static_cast<ft::TableId>(tid))) {
            std::printf("error NoSuchTable\n");
            return true;
        }
        ft::RevalidationReport report;
        if (dp.RemoveRule(static_cast<ft::TableId>(tid), rid, &report)) {
            std::printf("ok deleted rule %llu from table %llu\n",
                        static_cast<unsigned long long>(rid),
                        static_cast<unsigned long long>(tid));
            PrintRevalidation(report);
        } else {
            std::printf("error NotFound\n");
        }
    } else if (cmd == "tables") {
        std::printf("%zu table(s)\n", pipeline.TableCount());
        for (ft::TableId tid : pipeline.TableIds()) {
            std::printf("  table %u: %zu rule(s)\n", tid, pipeline.Find(tid)->Size());
        }
    } else if (cmd == "loadrules") {
        std::string path;
        if (!(in >> path)) {
            std::printf("error usage: loadrules <file>\n");
            return true;
        }
        const ft::RuleLoadReport report =
            ft::LoadRulesFromFile(path, table, &pipeline);
        for (const std::string& e : report.errors) {
            std::printf("error %s\n", e.c_str());
        }
        std::printf("ok loaded %zu of %zu rules\n", report.added, report.rows_read);
    } else if (cmd == "walk") {
        std::string a, b;
        std::uint64_t x = 0, start = 0;
        if (!(in >> a) || !ParseU64(a, &x)) {
            std::printf("error usage: walk <x> [table]\n");
            return true;
        }
        if (in >> b && !ParseU64(b, &start)) {
            std::printf("error table must be a number\n");
            return true;
        }
        PrintWalk(table, pipeline.Run(table, x, static_cast<ft::TableId>(start)));
    } else if (cmd == "lookup") {
        std::string a, b;
        std::uint64_t x = 0, start = 0;
        if (!(in >> a) || !ParseU64(a, &x)) {
            std::printf("error usage: lookup <x> [table]\n");
            return true;
        }
        if (in >> b && !ParseU64(b, &start)) {
            std::printf("error table must be a number\n");
            return true;
        }
        const ft::Datapath::Lookup r = dp.Run(x, static_cast<ft::TableId>(start));
        if (r.from_cache) {
            std::printf("ok %llu (cache hit)\n",
                        static_cast<unsigned long long>(r.walk.output));
        } else {
            PrintWalk(table, r.walk);
            if (r.walk.ok()) std::printf("   cached\n");
        }
    } else if (cmd == "cache") {
        std::string what;
        if (!(in >> what)) {
            PrintCache(dp);
        } else if (what == "clear") {
            dp.cache().Clear();
            std::printf("ok cache cleared\n");
        } else if (what == "size") {
            std::string arg;
            std::uint64_t n = 0;
            if (!(in >> arg) || !ParseU64(arg, &n)) {
                std::printf("error usage: cache size <n>\n");
                return true;
            }
            dp.cache().SetCapacity(static_cast<std::size_t>(n));
            std::printf("ok capacity %llu, %zu entries\n",
                        static_cast<unsigned long long>(n), dp.cache().Size());
        } else {
            std::printf("error usage: cache [clear|size <n>]\n");
        }
    } else if (cmd == "caching") {
        std::string what;
        if (!(in >> what) || (what != "on" && what != "off")) {
            std::printf("error usage: caching on|off\n");
            return true;
        }
        dp.SetCaching(what == "on");
        std::printf("ok caching %s\n", what.c_str());
    } else if (cmd == "policy") {
        std::string what;
        if (!(in >> what) || (what != "onchange" && what != "manual")) {
            std::printf("error usage: policy onchange|manual\n");
            return true;
        }
        dp.SetPolicy(what == "onchange" ? ft::RevalidationPolicy::OnChange
                                        : ft::RevalidationPolicy::Manual);
        std::printf("ok policy %s\n", what.c_str());
    } else if (cmd == "revalidate") {
        const ft::RevalidationReport r = dp.Revalidate();
        std::printf("ok swept %llu entr(ies)\n",
                    static_cast<unsigned long long>(r.checked));
        PrintRevalidation(r);
    } else {
        std::printf("error unknown command '%s' (try: help)\n", cmd.c_str());
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const ft::Registry registry = ft::BuiltinRegistry();
    ft::FunctionTable table;
    ft::Pipeline pipeline;
    ft::Datapath dp(&table, &pipeline, 1024);
    std::vector<ft::Cookie> order;  // insertion order, for stable listing

    // Sources named on the command line are loaded before the first command, so
    // the table and pipeline can start populated. Functions must come first,
    // since a rule resolves its function by name:
    //
    //   table_demo data/functions.db --rules data/pipeline.db
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--rules") {
            if (i + 1 >= argc) {
                std::printf("error --rules needs a file\n");
                return 2;
            }
            const ft::RuleLoadReport report =
                ft::LoadRulesFromFile(argv[++i], table, &pipeline);
            for (const std::string& e : report.errors) {
                std::printf("error %s\n", e.c_str());
            }
            std::printf("ok loaded %zu of %zu rules\n", report.added,
                        report.rows_read);
            continue;
        }
        const ft::LoadReport report = ft::LoadSpecsFromFile(arg, registry, &table);
        for (ft::Cookie c : report.cookies) {
            order.push_back(c);
            std::printf("ok cookie %llu %s\n", static_cast<unsigned long long>(c),
                        table.NameOf(c).c_str());
        }
        for (const std::string& e : report.errors) std::printf("error %s\n", e.c_str());
        std::printf("ok loaded %zu of %zu rows\n", report.added, report.rows_read);
    }

    const bool interactive = isatty(fileno(stdin)) != 0;
    if (interactive) std::printf("function table. type 'help' for commands.\n");

    std::string line;
    while (true) {
        if (interactive) {
            std::printf("> ");
            std::fflush(stdout);
        }
        if (!std::getline(std::cin, line)) break;
        if (!Dispatch(registry, table, pipeline, dp, line, order)) break;
    }
    return 0;
}
