// Command-driven front end over the function table.
//
// Reads one command per line from stdin, so it works interactively or from a
// piped script. The API is three calls: add, delete, run.
//
//   add <kind> [name]        add a function, prints its cookie
//   del <cookie>             delete a function
//   run <cookie> <x> [guard] run f(x); with a guard cookie, only if it is present
//   list                     show what is in the table
//   kinds                    show the function kinds available to add
//   help                     command summary
//   quit                     exit
//
// Lines that are empty or start with '#' are ignored.
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "function_table.h"

namespace {

// The function bodies the table can point at. C++ cannot define new ones at
// runtime, so `add` picks one of these by kind.
std::uint64_t Double(std::uint64_t x) { return x * 2; }
std::uint64_t Increment(std::uint64_t x) { return x + 1; }
std::uint64_t Square(std::uint64_t x) { return x * x; }
std::uint64_t Identity(std::uint64_t x) { return x; }

struct Kind {
    const char* name;
    ft::Func fn;
};

const Kind kKinds[] = {
    {"double", &Double},
    {"increment", &Increment},
    {"square", &Square},
    {"identity", &Identity},
};

ft::Func FindKind(const std::string& name) {
    for (const Kind& k : kKinds) {
        if (name == k.name) return k.fn;
    }
    return nullptr;
}

// Parses an unsigned integer. Returns false on anything that is not one.
bool ParseU64(const std::string& s, std::uint64_t* out) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != '\0') return false;
    *out = static_cast<std::uint64_t>(v);
    return true;
}

void PrintHelp() {
    std::printf(
        "commands:\n"
        "  add <kind> [name]           add a function, prints its cookie\n"
        "  del <cookie>                delete a function\n"
        "  run <cookie> <x> [guard]    run f(x), optionally only if guard is present\n"
        "  list                        list the table\n"
        "  kinds                       list addable function kinds\n"
        "  help                        this text\n"
        "  quit                        exit\n");
}

void PrintKinds() {
    std::printf("kinds:");
    for (const Kind& k : kKinds) std::printf(" %s", k.name);
    std::printf("\n");
}

void PrintResult(const ft::Result& r) {
    if (r.ok()) {
        std::printf("ok %llu\n", static_cast<unsigned long long>(r.output));
    } else {
        std::printf("error %s\n", ft::ToString(r.status));
    }
}

// Handles one command line. Returns false when asked to quit.
bool Dispatch(ft::FunctionTable& table, const std::string& line,
              std::vector<ft::Cookie>& order) {
    std::istringstream in(line);
    std::string cmd;
    if (!(in >> cmd)) return true;  // blank line
    if (cmd[0] == '#') return true;

    if (cmd == "quit" || cmd == "exit") return false;

    if (cmd == "help") {
        PrintHelp();
    } else if (cmd == "kinds") {
        PrintKinds();
    } else if (cmd == "add") {
        std::string kind, name;
        if (!(in >> kind)) {
            std::printf("error usage: add <kind> [name]\n");
            return true;
        }
        in >> name;  // optional
        ft::Func fn = FindKind(kind);
        if (fn == nullptr) {
            std::printf("error unknown kind '%s'\n", kind.c_str());
            return true;
        }
        const ft::Cookie c = table.Add(fn, name.empty() ? kind : name);
        order.push_back(c);
        std::printf("ok cookie %llu\n", static_cast<unsigned long long>(c));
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

int main() {
    ft::FunctionTable table;
    std::vector<ft::Cookie> order;  // insertion order, for stable listing

    const bool interactive = isatty(fileno(stdin)) != 0;
    if (interactive) {
        std::printf("function table. type 'help' for commands.\n");
    }

    std::string line;
    while (true) {
        if (interactive) {
            std::printf("> ");
            std::fflush(stdout);
        }
        if (!std::getline(std::cin, line)) break;
        if (!Dispatch(table, line, order)) break;
    }
    return 0;
}
