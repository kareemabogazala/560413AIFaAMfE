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

#include "function_table.h"
#include "registry.h"

namespace {

bool ParseU64(const std::string& s, std::uint64_t* out) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    *out = std::strtoull(s.c_str(), nullptr, 10);
    return true;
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
        "  help                        this text\n"
        "  quit                        exit\n");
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

// Handles one command line. Returns false when asked to quit.
bool Dispatch(const ft::Registry& registry, ft::FunctionTable& table,
              const std::string& line, std::vector<ft::Cookie>& order) {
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
    } else {
        std::printf("error unknown command '%s' (try: help)\n", cmd.c_str());
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const ft::Registry registry = ft::BuiltinRegistry();
    ft::FunctionTable table;
    std::vector<ft::Cookie> order;  // insertion order, for stable listing

    // An external source named on the command line is loaded before the first
    // command, so the table can start populated: table_demo data/functions.db
    for (int i = 1; i < argc; ++i) {
        const ft::LoadReport report = ft::LoadSpecsFromFile(argv[i], registry, &table);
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
        if (!Dispatch(registry, table, line, order)) break;
    }
    return 0;
}
