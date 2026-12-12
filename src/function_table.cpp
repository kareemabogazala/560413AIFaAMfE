#include "function_table.h"

namespace ft {

const char* ToString(Status s) {
    switch (s) {
        case Status::Ok:           return "Ok";
        case Status::NotFound:     return "NotFound";
        case Status::GuardMissing: return "GuardMissing";
        case Status::BadFunction:  return "BadFunction";
    }
    return "Unknown";
}

Cookie FunctionTable::Add(Func fn, std::string name) {
    if (fn == nullptr) return kNoCookie;
    const Cookie cookie = next_cookie_++;
    entries_.emplace(cookie, Entry{fn, std::move(name)});
    return cookie;
}

bool FunctionTable::Remove(Cookie cookie) {
    return entries_.erase(cookie) > 0;
}

bool FunctionTable::Contains(Cookie cookie) const {
    return entries_.find(cookie) != entries_.end();
}

const std::string& FunctionTable::NameOf(Cookie cookie) const {
    static const std::string kEmpty;
    auto it = entries_.find(cookie);
    return it == entries_.end() ? kEmpty : it->second.name;
}

Result FunctionTable::Run(Cookie target, std::uint64_t input) const {
    auto it = entries_.find(target);
    if (it == entries_.end()) return Result{Status::NotFound, 0};
    if (it->second.fn == nullptr) return Result{Status::BadFunction, 0};
    return Result{Status::Ok, it->second.fn(input)};
}

Result FunctionTable::RunIfPresent(Cookie target, Cookie guard, std::uint64_t input) const {
    if (guard != kNoCookie && !Contains(guard)) {
        return Result{Status::GuardMissing, 0};
    }
    return Run(target, input);
}

}  // namespace ft
