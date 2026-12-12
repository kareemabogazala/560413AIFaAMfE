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
//   policy onchange | manual | background revalidate inline, never, or on a thread
//   interval <ms>                         how often the background thread sweeps
//   revalidator                           background thread counters
//   revalidate                            sweep every cached entry now
//   wait                                  block until the background sweep is done
//
// Rule changes go through a controller, which can group them into a bundle:
// applied together or not at all, and one revalidation pass per bundle however
// many changes it carries. A traffic source can run lookups from its own
// threads while that happens.
//
//   bundle open                           start staging changes
//   bundle add <k=v ...>                  stage a rule
//   bundle del <table> <rule>             stage a removal
//   bundle show | commit | discard        inspect, apply, or throw away
//   controller                            controller counters
//   traffic start [keys] [threads]        start lookups in the background
//   traffic stop | traffic stats          stop it, or read its counters
//
//   help                                  command summary
//   quit                                  exit
//
// Lines that are empty or start with '#' are ignored.
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "cache.h"
#include "controller.h"
#include "experiment.h"
#include "function_table.h"
#include "json.h"
#include "pipeline.h"
#include "registry.h"
#include "traffic.h"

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
        "  policy onchange|manual|background   inline, never, or on a thread\n"
        "  interval <ms>               background sweep interval\n"
        "  revalidator                 background thread counters\n"
        "  revalidate                  sweep every cached entry now\n"
        "  wait                        block until the background sweep is done\n"
        "control plane:\n"
        "  bundle open                 start staging changes\n"
        "  bundle add <k=v ...>        stage a rule\n"
        "  bundle del <table> <rule>   stage a removal\n"
        "  bundle show                 what is staged\n"
        "  bundle commit               apply all of it, or none of it\n"
        "  bundle discard              throw the staged changes away\n"
        "  controller                  controller counters\n"
        "  traffic start [keys] [thr]  run lookups in the background\n"
        "  traffic stop|stats          stop it, or read its counters\n"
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
    // A snapshot, not the live cache: the background thread may be rewriting
    // entries while this prints.
    const ft::Datapath::Snapshot snap = dp.TakeSnapshot();
    const ft::CacheStats& s = snap.stats;
    std::printf("cache %s, %zu of %zu entries, policy %s\n",
                dp.caching() ? "on" : "off", snap.size, snap.capacity,
                ft::ToString(dp.policy()));
    std::printf("  hits %llu, misses %llu, hit rate %.1f%%\n",
                static_cast<unsigned long long>(s.hits),
                static_cast<unsigned long long>(s.misses), s.hit_rate() * 100.0);
    std::printf("  inserts %llu, evictions %llu, invalidations %llu, sweeps %llu\n",
                static_cast<unsigned long long>(s.inserts),
                static_cast<unsigned long long>(s.evictions),
                static_cast<unsigned long long>(s.invalidations),
                static_cast<unsigned long long>(dp.sweeps()));
    for (const ft::PathCache::Entry& e : snap.entries) {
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

void PrintRevalidator(const ft::Datapath& dp) {
    const ft::Revalidator* r = dp.revalidator();
    if (r == nullptr) {
        std::printf("no background revalidator (policy %s)\n",
                    ft::ToString(dp.policy()));
        return;
    }
    const ft::Revalidator::Stats s = r->stats();
    std::printf("background revalidator: %s, interval %lld ms\n",
                r->running() ? "running" : "stopped",
                static_cast<long long>(r->interval().count()));
    std::printf("  marks %llu, coalesced %llu, pending %zu\n",
                static_cast<unsigned long long>(s.marks),
                static_cast<unsigned long long>(s.coalesced), s.pending);
    std::printf("  wakeups %llu (%llu idle), passes %llu, table sweeps %llu\n",
                static_cast<unsigned long long>(s.wakeups),
                static_cast<unsigned long long>(s.idle_wakeups),
                static_cast<unsigned long long>(s.passes),
                static_cast<unsigned long long>(s.tables_swept));
    std::printf("  checked %llu, confirmed %llu, repaired %llu, dropped %llu\n",
                static_cast<unsigned long long>(s.checked),
                static_cast<unsigned long long>(s.confirmed),
                static_cast<unsigned long long>(s.repaired),
                static_cast<unsigned long long>(s.dropped));
}

void PrintCommit(const ft::CommitReport& r) {
    if (!r.ok) {
        std::printf("error bundle %llu rejected: %s (nothing applied)\n",
                    static_cast<unsigned long long>(r.bundle), r.error.c_str());
        return;
    }
    std::printf("ok bundle %llu committed: %zu change(s), %zu table(s), %.3f ms\n",
                static_cast<unsigned long long>(r.bundle), r.applied, r.tables.size(),
                r.millis);
    if (!r.added.empty()) {
        std::printf("   rules");
        for (const ft::RuleId id : r.added) {
            std::printf(" %llu", static_cast<unsigned long long>(id));
        }
        std::printf("\n");
    }
    if (r.swept_inline) PrintRevalidation(r.sweep);
}

void PrintController(const ft::Controller& ctl) {
    const ft::Controller::Stats s = ctl.stats();
    std::printf("controller '%s': %zu rule(s) in %zu table(s)\n", ctl.name().c_str(),
                ctl.RuleCount(), ctl.Tables().size());
    std::printf("  bundles opened %llu, committed %llu, rejected %llu, discarded %llu\n",
                static_cast<unsigned long long>(s.bundles_opened),
                static_cast<unsigned long long>(s.bundles_committed),
                static_cast<unsigned long long>(s.bundles_rejected),
                static_cast<unsigned long long>(s.bundles_discarded));
    std::printf("  changes staged %llu, applied %llu (added %llu, deleted %llu)\n",
                static_cast<unsigned long long>(s.changes_staged),
                static_cast<unsigned long long>(s.changes_applied),
                static_cast<unsigned long long>(s.rules_added),
                static_cast<unsigned long long>(s.rules_deleted));
    const std::vector<ft::BundleId> open = ctl.OpenBundles();
    for (const ft::BundleId b : open) {
        std::printf("  bundle %llu open, %zu staged\n",
                    static_cast<unsigned long long>(b), ctl.StagedCount(b));
    }
}

void PrintTraffic(const ft::TrafficStats& s, const ft::TrafficConfig& c) {
    std::printf("traffic: seed %llu, %llu keys, %zu thread(s)\n",
                static_cast<unsigned long long>(c.seed),
                static_cast<unsigned long long>(c.keyspace), c.threads);
    std::printf("  %llu lookups, %llu hits, %llu misses, %llu failed, %.1f%% hit rate\n",
                static_cast<unsigned long long>(s.lookups),
                static_cast<unsigned long long>(s.hits),
                static_cast<unsigned long long>(s.misses),
                static_cast<unsigned long long>(s.failed), s.hit_rate() * 100.0);
    std::printf("  %.3f ms, %.0f lookups/s, %.1f ns each\n", s.millis, s.per_second(),
                s.ns_per_lookup());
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
struct Session {
    ft::BundleId bundle = ft::kNoBundle;  // the bundle being staged, if any
    ft::TrafficConfig traffic;
    std::unique_ptr<ft::TrafficSource> source;
};

bool Dispatch(const ft::Registry& registry, ft::FunctionTable& table,
              ft::Pipeline& pipeline, ft::Datapath& dp, ft::Controller& ctl,
              Session& session, const std::string& line,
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
        const ft::CommitReport commit = ctl.AddRule(spec.table, rule);
        if (!commit.ok) {
            std::printf("error %s\n", commit.error.c_str());
            return true;
        }
        std::printf("ok rule %llu in table %u\n",
                    static_cast<unsigned long long>(commit.added.front()), spec.table);
        if (commit.swept_inline) PrintRevalidation(commit.sweep);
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
        const ft::CommitReport commit =
            ctl.DeleteRule(static_cast<ft::TableId>(tid), rid);
        if (commit.ok) {
            std::printf("ok deleted rule %llu from table %llu\n",
                        static_cast<unsigned long long>(rid),
                        static_cast<unsigned long long>(tid));
            if (commit.swept_inline) PrintRevalidation(commit.sweep);
        } else {
            std::printf("error %s\n", commit.error.c_str());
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
        if (!(in >> what)) {
            std::printf("error usage: policy onchange|manual|background\n");
            return true;
        }
        if (what == "onchange") {
            dp.SetPolicy(ft::RevalidationPolicy::OnChange);
        } else if (what == "manual") {
            dp.SetPolicy(ft::RevalidationPolicy::Manual);
        } else if (what == "background") {
            dp.SetPolicy(ft::RevalidationPolicy::Background);
        } else {
            std::printf("error usage: policy onchange|manual|background\n");
            return true;
        }
        std::printf("ok policy %s\n", what.c_str());
    } else if (cmd == "interval") {
        std::string arg;
        std::uint64_t ms = 0;
        if (!(in >> arg) || !ParseU64(arg, &ms)) {
            std::printf("error usage: interval <ms>\n");
            return true;
        }
        dp.SetRevalidationInterval(std::chrono::milliseconds(ms));
        std::printf("ok interval %llu ms\n", static_cast<unsigned long long>(ms));
    } else if (cmd == "revalidator") {
        PrintRevalidator(dp);
    } else if (cmd == "wait") {
        if (dp.revalidator() == nullptr) {
            std::printf("error no background revalidator\n");
            return true;
        }
        dp.revalidator()->WaitIdle();
        std::printf("ok swept\n");
        PrintRevalidator(dp);
    } else if (cmd == "revalidate") {
        const ft::RevalidationReport r = dp.Revalidate();
        std::printf("ok swept %llu entr(ies)\n",
                    static_cast<unsigned long long>(r.checked));
        PrintRevalidation(r);
    } else if (cmd == "bundle") {
        std::string what;
        if (!(in >> what)) {
            std::printf("error usage: bundle open|add|del|show|commit|discard\n");
            return true;
        }
        if (what == "open") {
            if (session.bundle != ft::kNoBundle) {
                std::printf("error bundle %llu is already open (commit or discard it)\n",
                            static_cast<unsigned long long>(session.bundle));
                return true;
            }
            session.bundle = ctl.OpenBundle();
            std::printf("ok bundle %llu open\n",
                        static_cast<unsigned long long>(session.bundle));
        } else if (what == "add" || what == "del" || what == "show" ||
                   what == "commit" || what == "discard") {
            if (session.bundle == ft::kNoBundle) {
                std::printf("error no open bundle (try: bundle open)\n");
                return true;
            }
            if (what == "add") {
                std::string rest, token;
                while (in >> token) rest += (rest.empty() ? "" : " ") + token;
                ft::RuleSpec spec;
                std::string error;
                if (!ft::ParseRuleLine(rest, &spec, &error)) {
                    std::printf("error %s\n", error.c_str());
                    return true;
                }
                if (!ctl.StageAddByName(session.bundle, spec.table, spec.priority,
                                        spec.match, spec.mask, spec.function_name,
                                        spec.has_goto, spec.next_table, &error)) {
                    std::printf("error %s\n", error.c_str());
                    return true;
                }
                std::printf("ok staged, %zu change(s) in bundle %llu\n",
                            ctl.StagedCount(session.bundle),
                            static_cast<unsigned long long>(session.bundle));
            } else if (what == "del") {
                std::string a, b;
                std::uint64_t tid = 0, rid = 0;
                if (!(in >> a >> b) || !ParseU64(a, &tid) || !ParseU64(b, &rid)) {
                    std::printf("error usage: bundle del <table> <rule>\n");
                    return true;
                }
                std::string error;
                if (!ctl.StageDelete(session.bundle, static_cast<ft::TableId>(tid), rid,
                                     &error)) {
                    std::printf("error %s\n", error.c_str());
                    return true;
                }
                std::printf("ok staged, %zu change(s) in bundle %llu\n",
                            ctl.StagedCount(session.bundle),
                            static_cast<unsigned long long>(session.bundle));
            } else if (what == "show") {
                const std::vector<ft::Datapath::Change> staged =
                    ctl.Staged(session.bundle);
                std::printf("bundle %llu, %zu change(s)\n",
                            static_cast<unsigned long long>(session.bundle),
                            staged.size());
                for (const ft::Datapath::Change& c : staged) {
                    if (c.kind == ft::Datapath::Change::Kind::Add) {
                        std::printf("  add table %u %s\n", c.table,
                                    c.rule.ToString().c_str());
                    } else {
                        std::printf("  delete table %u rule %llu\n", c.table,
                                    static_cast<unsigned long long>(c.rule_id));
                    }
                }
            } else if (what == "commit") {
                PrintCommit(ctl.Commit(session.bundle));
                session.bundle = ft::kNoBundle;
            } else {
                ctl.DiscardBundle(session.bundle);
                std::printf("ok bundle %llu discarded, nothing applied\n",
                            static_cast<unsigned long long>(session.bundle));
                session.bundle = ft::kNoBundle;
            }
        } else {
            std::printf("error usage: bundle open|add|del|show|commit|discard\n");
        }
    } else if (cmd == "controller") {
        PrintController(ctl);
    } else if (cmd == "traffic") {
        std::string what;
        if (!(in >> what)) {
            std::printf("error usage: traffic start|stop|stats\n");
            return true;
        }
        if (what == "start") {
            if (session.source && session.source->running()) {
                std::printf("error traffic is already running\n");
                return true;
            }
            std::string a, b;
            std::uint64_t keys = 0, threads = 0;
            if (in >> a && ParseU64(a, &keys) && keys > 0) session.traffic.keyspace = keys;
            if (in >> b && ParseU64(b, &threads) && threads > 0) {
                session.traffic.threads = static_cast<std::size_t>(threads);
            }
            session.source.reset(new ft::TrafficSource(&dp, session.traffic));
            session.source->Start();
            std::printf("ok traffic started: %llu keys, %zu thread(s), seed %llu\n",
                        static_cast<unsigned long long>(session.traffic.keyspace),
                        session.traffic.threads,
                        static_cast<unsigned long long>(session.traffic.seed));
        } else if (what == "stop") {
            if (!session.source) {
                std::printf("error traffic is not running\n");
                return true;
            }
            session.source->Stop();
            PrintTraffic(session.source->stats(), session.traffic);
        } else if (what == "stats") {
            if (!session.source) {
                std::printf("error traffic has not been started\n");
                return true;
            }
            PrintTraffic(session.source->stats(), session.traffic);
        } else {
            std::printf("error usage: traffic start|stop|stats\n");
        }
    } else {
        std::printf("error unknown command '%s' (try: help)\n", cmd.c_str());
    }
    return true;
}

}  // namespace

namespace {

// Reads a whole stream. "-" means stdin, so a config can be piped in.
bool ReadAll(const std::string& path, std::string* out) {
    if (path == "-") {
        std::ostringstream buffer;
        buffer << std::cin.rdbuf();
        *out = buffer.str();
        return true;
    }
    std::ifstream in(path);
    if (!in) return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    *out = buffer.str();
    return true;
}

// The machine interface: one config in, one JSON summary out, nothing else on
// stdout. Exit code 0 if the experiment ran, 1 if it could not.
int RunOneExperiment(const std::string& path) {
    std::string text;
    if (!ReadAll(path, &text)) {
        json::Value out = json::Value::NewObject();
        out.Set("ok", false);
        out.Set("error", "cannot read '" + path + "'");
        std::printf("%s\n", out.Dump().c_str());
        return 1;
    }
    const json::Value result = ft::RunExperimentFromJson(text);
    std::printf("%s\n", result.Dump().c_str());
    return result["ok"].AsBool() ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    // --run <file|-> is the machine interface. Everything else is the
    // interactive command loop.
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--run") {
            if (i + 1 >= argc) {
                std::printf("{\"ok\": false, \"error\": \"--run needs a file or -\"}\n");
                return 1;
            }
            return RunOneExperiment(argv[i + 1]);
        }
    }

    const ft::Registry registry = ft::BuiltinRegistry();
    ft::FunctionTable table;
    ft::Pipeline pipeline;
    ft::Datapath dp(&table, &pipeline, 1024);
    ft::Controller ctl(&dp, &table, &pipeline, "cli");
    Session session;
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
        if (!Dispatch(registry, table, pipeline, dp, ctl, session, line, order)) break;
    }
    return 0;
}
