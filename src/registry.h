// A registry of function kinds, and a loader that fills a FunctionTable from an
// external source.
//
// The function bodies are compiled in. What lives outside the binary is the
// decision of WHICH kinds go into the table and WITH WHAT PARAMETERS. A row
// such as
//
//     kind=translate table_id=7 cost_profile=slow name=tr7
//
// names a compiled-in kind, so the registry can build a closure that carries
// table_id=7 and hand it to FunctionTable::Add. Changing rows changes the
// table; only a genuinely new kind of work needs a rebuild.
#ifndef REGISTRY_H
#define REGISTRY_H

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "function_table.h"

namespace ft {

// Parses an unsigned integer, decimal or 0x-prefixed hex. Returns false on
// anything else. Shared so every row parser accepts the same number syntax.
bool ParseNumber(const std::string& text, std::uint64_t* out);

// The parameters of one row, as key -> value text.
class Params {
  public:
    void Set(const std::string& key, std::string value);
    bool Has(const std::string& key) const;

    // Returns the value, or `fallback` when the key is absent.
    std::string GetString(const std::string& key, const std::string& fallback = "") const;

    // Returns the value parsed as an integer. On an absent key returns
    // `fallback`; on a value that is not a number sets *bad to true.
    std::uint64_t GetU64(const std::string& key, std::uint64_t fallback,
                         bool* bad = nullptr) const;

    // "table_id=7 cost_profile=slow", in key order. For logging and listing.
    std::string ToString() const;

    const std::map<std::string, std::string>& all() const { return kv_; }

  private:
    std::map<std::string, std::string> kv_;
};

// One row of the external source: which kind, with which parameters.
struct FunctionSpec {
    std::string kind;   // must name a registered kind
    std::string name;   // display label; defaults to kind + params
    Params params;
};

// Builds a callable for one spec. Returns an empty Func and sets *error when
// the parameters do not make sense.
using Factory = Func (*)(const Params& params, std::string* error);

class Registry {
  public:
    // Registers a kind. Returns false if the name is already taken.
    bool Register(std::string kind, Factory factory, std::string help);

    bool Has(const std::string& kind) const;
    std::vector<std::string> Kinds() const;             // sorted
    std::string HelpFor(const std::string& kind) const; // "" if unknown

    // Looks the kind up and builds the function. Empty Func on failure.
    Func Build(const FunctionSpec& spec, std::string* error) const;

    // Builds the spec and adds it to `table`. Returns the new cookie, or
    // kNoCookie with *error set.
    Cookie Instantiate(const FunctionSpec& spec, FunctionTable* table,
                       std::string* error) const;

  private:
    struct Kind {
        Factory factory = nullptr;
        std::string help;
    };
    std::map<std::string, Kind> kinds_;
};

// A registry holding the built-in kinds: identity, scale, offset, power,
// constant, translate.
Registry BuiltinRegistry();

// --- the external source -------------------------------------------------
//
// One row per line of key=value pairs, '#' starts a comment, blank lines are
// skipped. This stands in for a DB table; swapping in a real query means
// producing the same FunctionSpec values.

// Parses one row. Returns false and sets *error on a malformed line.
bool ParseSpecLine(const std::string& line, FunctionSpec* spec, std::string* error);

struct LoadReport {
    std::size_t rows_read = 0;
    std::size_t added = 0;
    std::vector<Cookie> cookies;
    std::vector<std::string> errors;  // one per rejected row, with line number
};

// Reads `path` and instantiates every row into `table`. A bad row is reported
// and skipped; the rest still load.
LoadReport LoadSpecsFromFile(const std::string& path, const Registry& registry,
                             FunctionTable* table);

}  // namespace ft

#endif  // REGISTRY_H
