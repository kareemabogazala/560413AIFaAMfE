#include "registry.h"

#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace ft {

bool ParseNumber(const std::string& s, std::uint64_t* out) {
    if (s.empty()) return false;
    int base = 10;
    std::size_t start = 0;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        start = 2;
    }
    if (start >= s.size()) return false;
    for (std::size_t i = start; i < s.size(); ++i) {
        const char c = s[i];
        const bool digit = c >= '0' && c <= '9';
        const bool hex = base == 16 && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'));
        if (!digit && !hex) return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s.c_str() + start, &end, base);
    if (errno != 0 || end == nullptr || *end != '\0') return false;
    *out = static_cast<std::uint64_t>(v);
    return true;
}

namespace {

// A deterministic 64-bit mix (splitmix64 finalizer). Same input, same output,
// every run: the simulator needs f to be reproducible.
std::uint64_t Mix(std::uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

// --- the built-in kinds --------------------------------------------------
//
// Each factory reads its parameters once and returns a closure that carries
// them. That is why Func is a std::function: a bare pointer has nowhere to
// keep table_id.

Func MakeIdentity(const Params&, std::string*) {
    return [](std::uint64_t x) { return x; };
}

Func MakeConstant(const Params& p, std::string* error) {
    bool bad = false;
    const std::uint64_t value = p.GetU64("value", 0, &bad);
    if (bad) {
        *error = "parameter 'value' must be a non-negative integer";
        return Func();
    }
    return [value](std::uint64_t) { return value; };
}

Func MakeScale(const Params& p, std::string* error) {
    bool bad = false;
    const std::uint64_t factor = p.GetU64("factor", 2, &bad);
    if (bad) {
        *error = "parameter 'factor' must be a non-negative integer";
        return Func();
    }
    return [factor](std::uint64_t x) { return x * factor; };
}

Func MakeOffset(const Params& p, std::string* error) {
    bool bad = false;
    const std::uint64_t delta = p.GetU64("delta", 1, &bad);
    if (bad) {
        *error = "parameter 'delta' must be a non-negative integer";
        return Func();
    }
    return [delta](std::uint64_t x) { return x + delta; };
}

Func MakePower(const Params& p, std::string* error) {
    bool bad = false;
    const std::uint64_t exp = p.GetU64("exp", 2, &bad);
    if (bad) {
        *error = "parameter 'exp' must be a non-negative integer";
        return Func();
    }
    if (exp > 64) {
        *error = "parameter 'exp' must be at most 64";
        return Func();
    }
    return [exp](std::uint64_t x) {
        std::uint64_t r = 1;
        for (std::uint64_t i = 0; i < exp; ++i) r *= x;
        return r;
    };
}

// The OVS-shaped one: a pure lookup/translation under a fixed configuration.
// table_id selects the configuration, so two entries of the same kind with
// different table_ids are different functions. cost_profile is carried but not
// yet acted on; the simulator will read it to pick fast/slow path costs.
Func MakeTranslate(const Params& p, std::string* error) {
    bool bad = false;
    const std::uint64_t table_id = p.GetU64("table_id", 0, &bad);
    if (bad) {
        *error = "parameter 'table_id' must be a non-negative integer";
        return Func();
    }
    const std::string profile = p.GetString("cost_profile", "fast");
    if (profile != "fast" && profile != "slow") {
        *error = "parameter 'cost_profile' must be 'fast' or 'slow'";
        return Func();
    }
    return [table_id](std::uint64_t x) {
        return Mix(x ^ (table_id * 0x9e3779b97f4a7c15ull));
    };
}

}  // namespace

// --- Params ---------------------------------------------------------------

void Params::Set(const std::string& key, std::string value) {
    kv_[key] = std::move(value);
}

bool Params::Has(const std::string& key) const {
    return kv_.find(key) != kv_.end();
}

std::string Params::GetString(const std::string& key, const std::string& fallback) const {
    auto it = kv_.find(key);
    return it == kv_.end() ? fallback : it->second;
}

std::uint64_t Params::GetU64(const std::string& key, std::uint64_t fallback,
                             bool* bad) const {
    if (bad != nullptr) *bad = false;
    auto it = kv_.find(key);
    if (it == kv_.end()) return fallback;
    std::uint64_t v = 0;
    if (!ParseNumber(it->second, &v)) {
        if (bad != nullptr) *bad = true;
        return fallback;
    }
    return v;
}

std::string Params::ToString() const {
    std::string out;
    for (const auto& kv : kv_) {
        if (!out.empty()) out += " ";
        out += kv.first + "=" + kv.second;
    }
    return out;
}

// --- Registry ---------------------------------------------------------------

bool Registry::Register(std::string kind, Factory factory, std::string help) {
    if (factory == nullptr || kinds_.count(kind) > 0) return false;
    kinds_.emplace(std::move(kind), Kind{factory, std::move(help)});
    return true;
}

bool Registry::Has(const std::string& kind) const {
    return kinds_.find(kind) != kinds_.end();
}

std::vector<std::string> Registry::Kinds() const {
    std::vector<std::string> out;
    out.reserve(kinds_.size());
    for (const auto& kv : kinds_) out.push_back(kv.first);
    return out;  // std::map keeps them sorted
}

std::string Registry::HelpFor(const std::string& kind) const {
    auto it = kinds_.find(kind);
    return it == kinds_.end() ? std::string() : it->second.help;
}

Func Registry::Build(const FunctionSpec& spec, std::string* error) const {
    auto it = kinds_.find(spec.kind);
    if (it == kinds_.end()) {
        *error = "unknown kind '" + spec.kind + "'";
        return Func();
    }
    std::string local;
    Func fn = it->second.factory(spec.params, &local);
    if (!fn) {
        *error = local.empty() ? "kind '" + spec.kind + "' rejected its parameters" : local;
        return Func();
    }
    return fn;
}

Cookie Registry::Instantiate(const FunctionSpec& spec, FunctionTable* table,
                             std::string* error) const {
    Func fn = Build(spec, error);
    if (!fn) return kNoCookie;

    std::string label = spec.name;
    if (label.empty()) {
        label = spec.kind;
        const std::string params = spec.params.ToString();
        if (!params.empty()) label += "(" + params + ")";
    }
    const Cookie cookie = table->Add(std::move(fn), label);
    if (cookie == kNoCookie) *error = "table refused the function";
    return cookie;
}

Registry BuiltinRegistry() {
    Registry r;
    r.Register("identity", &MakeIdentity, "f(x) = x");
    r.Register("constant", &MakeConstant, "f(x) = value           [value=0]");
    r.Register("scale",    &MakeScale,    "f(x) = x * factor      [factor=2]");
    r.Register("offset",   &MakeOffset,   "f(x) = x + delta       [delta=1]");
    r.Register("power",    &MakePower,    "f(x) = x ^ exp         [exp=2]");
    r.Register("translate", &MakeTranslate,
               "deterministic lookup   [table_id=0 cost_profile=fast]");
    return r;
}

// --- the external source -----------------------------------------------------

bool ParseSpecLine(const std::string& line, FunctionSpec* spec, std::string* error) {
    *spec = FunctionSpec();
    std::istringstream in(line);
    std::string token;
    bool any = false;
    while (in >> token) {
        if (token[0] == '#') break;  // trailing comment
        const std::size_t eq = token.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 == token.size()) {
            *error = "expected key=value, got '" + token + "'";
            return false;
        }
        const std::string key = token.substr(0, eq);
        std::string value = token.substr(eq + 1);
        if (key == "kind") {
            spec->kind = std::move(value);
        } else if (key == "name") {
            spec->name = std::move(value);
        } else {
            spec->params.Set(key, std::move(value));
        }
        any = true;
    }
    if (!any) {
        *error = "empty row";
        return false;
    }
    if (spec->kind.empty()) {
        *error = "row has no 'kind'";
        return false;
    }
    return true;
}

LoadReport LoadSpecsFromFile(const std::string& path, const Registry& registry,
                             FunctionTable* table) {
    LoadReport report;
    std::ifstream in(path);
    if (!in) {
        report.errors.push_back("cannot open '" + path + "'");
        return report;
    }

    std::string line;
    std::size_t lineno = 0;
    while (std::getline(in, line)) {
        ++lineno;
        // Skip blank lines and whole-line comments.
        std::size_t first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#') continue;

        ++report.rows_read;
        const std::string where = path + ":" + std::to_string(lineno) + ": ";

        FunctionSpec spec;
        std::string error;
        if (!ParseSpecLine(line, &spec, &error)) {
            report.errors.push_back(where + error);
            continue;
        }
        const Cookie cookie = registry.Instantiate(spec, table, &error);
        if (cookie == kNoCookie) {
            report.errors.push_back(where + error);
            continue;
        }
        ++report.added;
        report.cookies.push_back(cookie);
    }
    return report;
}

}  // namespace ft
