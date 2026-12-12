// A single table of functions.
//
// Each entry holds:
//   - a cookie: a unique handle the table hands back when you add the function
//   - a function pointer: the work itself, f(input) -> output
//
// The other side of the interface can ask: "run function X, guarded by function Z".
// The table runs X only if Z is still registered. Nothing else is implied: Z is
// not called, it is only required to be present.
#ifndef FUNCTION_TABLE_H
#define FUNCTION_TABLE_H

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

namespace ft {

// Cookie 0 is never handed out, so it can mean "no function".
using Cookie = std::uint64_t;
constexpr Cookie kNoCookie = 0;

// The one function shape the table stores for now.
//
// This is a std::function, not a bare function pointer, so an entry can hold a
// closure that carries its own parameters (table_id, a factor, a cost profile).
// A plain function pointer still converts to it, so nothing that worked before
// stops working.
using Func = std::function<std::uint64_t(std::uint64_t input)>;

enum class Status {
    Ok,            // target ran, output is valid
    NotFound,      // target cookie is not in the table
    GuardMissing,  // guard cookie is not in the table, so target did not run
    BadFunction,   // entry exists but holds a null pointer
};

const char* ToString(Status s);

struct Result {
    Status status = Status::NotFound;
    std::uint64_t output = 0;  // meaningful only when status == Ok
    bool ok() const { return status == Status::Ok; }
};

class FunctionTable {
  public:
    // Adds a function and returns its fresh cookie. Returns kNoCookie if fn is empty.
    Cookie Add(Func fn, std::string name = "");

    // Removes the entry. Returns false if the cookie was not in the table.
    bool Remove(Cookie cookie);

    bool Contains(Cookie cookie) const;
    std::size_t Size() const { return entries_.size(); }
    const std::string& NameOf(Cookie cookie) const;  // "" if unknown

    // Returns the cookie of the first entry with this name, or kNoCookie.
    // Names are labels, not keys: nothing stops two entries sharing one.
    Cookie FindByName(const std::string& name) const;

    // Runs the function behind `target`.
    Result Run(Cookie target, std::uint64_t input) const;

    // Runs `target` only if `guard` is present in the table.
    // A guard of kNoCookie means "no guard", and this behaves like Run above.
    Result RunIfPresent(Cookie target, Cookie guard, std::uint64_t input) const;

  private:
    struct Entry {
        Func fn;
        std::string name;
    };

    Cookie next_cookie_ = 1;
    std::unordered_map<Cookie, Entry> entries_;
};

}  // namespace ft

#endif  // FUNCTION_TABLE_H
