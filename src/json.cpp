#include "json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace json {
namespace {

const Value& NullValue() {
    static const Value kNull;
    return kNull;
}

void AppendEscaped(const std::string& s, std::string* out) {
    out->push_back('"');
    for (const char c : s) {
        switch (c) {
            case '"':  *out += "\\\""; break;
            case '\\': *out += "\\\\"; break;
            case '\n': *out += "\\n"; break;
            case '\r': *out += "\\r"; break;
            case '\t': *out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    *out += buf;
                } else {
                    out->push_back(c);
                }
        }
    }
    out->push_back('"');
}

// Numbers come out as integers when they are integral, because a rule count of
// 1000 reads better than 1000.0 and a Python client gets an int back.
void AppendNumber(double n, std::string* out) {
    char buf[64];
    if (std::isfinite(n) && n == std::floor(n) && std::fabs(n) < 1e15) {
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(n));
    } else if (!std::isfinite(n)) {
        *out += "null";  // JSON has no infinity or NaN
        return;
    } else {
        std::snprintf(buf, sizeof(buf), "%.6f", n);
    }
    *out += buf;
}

class Parser {
  public:
    Parser(const std::string& text, std::string* error) : s_(text), error_(error) {}

    bool Run(Value* out) {
        SkipSpace();
        if (!ParseValue(out)) return false;
        SkipSpace();
        if (i_ != s_.size()) return Fail("trailing characters");
        return true;
    }

  private:
    bool Fail(const std::string& why) {
        *error_ = why + " at offset " + std::to_string(i_);
        return false;
    }

    void SkipSpace() {
        while (i_ < s_.size()) {
            const char c = s_[i_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++i_;
            } else if (c == '/' && i_ + 1 < s_.size() && s_[i_ + 1] == '/') {
                // Comments are not JSON, but a hand-written config wants them.
                while (i_ < s_.size() && s_[i_] != '\n') ++i_;
            } else {
                return;
            }
        }
    }

    bool Literal(const char* word, Value value, Value* out) {
        const std::size_t n = std::char_traits<char>::length(word);
        if (s_.compare(i_, n, word) != 0) return Fail("unexpected token");
        i_ += n;
        *out = std::move(value);
        return true;
    }

    bool ParseValue(Value* out) {
        if (i_ >= s_.size()) return Fail("unexpected end of input");
        switch (s_[i_]) {
            case '{': return ParseObject(out);
            case '[': return ParseArray(out);
            case '"': {
                std::string str;
                if (!ParseString(&str)) return false;
                *out = Value(std::move(str));
                return true;
            }
            case 't': return Literal("true", Value(true), out);
            case 'f': return Literal("false", Value(false), out);
            case 'n': return Literal("null", Value(), out);
            default: return ParseNumber(out);
        }
    }

    bool ParseObject(Value* out) {
        ++i_;  // '{'
        Value obj = Value::NewObject();
        SkipSpace();
        if (i_ < s_.size() && s_[i_] == '}') {
            ++i_;
            *out = std::move(obj);
            return true;
        }
        while (true) {
            SkipSpace();
            if (i_ >= s_.size() || s_[i_] != '"') return Fail("expected a key");
            std::string key;
            if (!ParseString(&key)) return false;
            SkipSpace();
            if (i_ >= s_.size() || s_[i_] != ':') return Fail("expected ':'");
            ++i_;
            SkipSpace();
            Value value;
            if (!ParseValue(&value)) return false;
            obj.Set(key, std::move(value));
            SkipSpace();
            if (i_ < s_.size() && s_[i_] == ',') {
                ++i_;
                continue;
            }
            if (i_ < s_.size() && s_[i_] == '}') {
                ++i_;
                *out = std::move(obj);
                return true;
            }
            return Fail("expected ',' or '}'");
        }
    }

    bool ParseArray(Value* out) {
        ++i_;  // '['
        Value arr = Value::NewArray();
        SkipSpace();
        if (i_ < s_.size() && s_[i_] == ']') {
            ++i_;
            *out = std::move(arr);
            return true;
        }
        while (true) {
            SkipSpace();
            Value value;
            if (!ParseValue(&value)) return false;
            arr.Push(std::move(value));
            SkipSpace();
            if (i_ < s_.size() && s_[i_] == ',') {
                ++i_;
                continue;
            }
            if (i_ < s_.size() && s_[i_] == ']') {
                ++i_;
                *out = std::move(arr);
                return true;
            }
            return Fail("expected ',' or ']'");
        }
    }

    bool ParseString(std::string* out) {
        ++i_;  // '"'
        out->clear();
        while (i_ < s_.size()) {
            const char c = s_[i_++];
            if (c == '"') return true;
            if (c != '\\') {
                out->push_back(c);
                continue;
            }
            if (i_ >= s_.size()) return Fail("unterminated escape");
            const char e = s_[i_++];
            switch (e) {
                case '"':  out->push_back('"'); break;
                case '\\': out->push_back('\\'); break;
                case '/':  out->push_back('/'); break;
                case 'b':  out->push_back('\b'); break;
                case 'f':  out->push_back('\f'); break;
                case 'n':  out->push_back('\n'); break;
                case 'r':  out->push_back('\r'); break;
                case 't':  out->push_back('\t'); break;
                default: return Fail("unsupported escape");
            }
        }
        return Fail("unterminated string");
    }

    bool ParseNumber(Value* out) {
        const std::size_t start = i_;
        if (i_ < s_.size() && (s_[i_] == '-' || s_[i_] == '+')) ++i_;
        bool any = false;
        while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') {
            ++i_;
            any = true;
        }
        if (i_ < s_.size() && s_[i_] == '.') {
            ++i_;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') {
                ++i_;
                any = true;
            }
        }
        if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
            ++i_;
            if (i_ < s_.size() && (s_[i_] == '-' || s_[i_] == '+')) ++i_;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
        }
        if (!any) {
            i_ = start;
            return Fail("expected a value");
        }
        *out = Value(std::strtod(s_.substr(start, i_ - start).c_str(), nullptr));
        return true;
    }

    const std::string& s_;
    std::string* error_;
    std::size_t i_ = 0;
};

}  // namespace

const Value& Value::operator[](const std::string& key) const {
    if (type_ != Type::Object) return NullValue();
    auto it = object_.find(key);
    return it == object_.end() ? NullValue() : it->second;
}

bool Value::Has(const std::string& key) const {
    return type_ == Type::Object && object_.find(key) != object_.end();
}

std::string Value::Dump(int indent) const {
    std::string out;
    DumpTo(&out, indent, 0);
    return out;
}

void Value::DumpTo(std::string* out, int indent, int depth) const {
    const std::string pad = indent > 0 ? std::string((depth + 1) * indent, ' ') : "";
    const std::string close_pad = indent > 0 ? std::string(depth * indent, ' ') : "";
    const char* newline = indent > 0 ? "\n" : "";
    const char* space = indent > 0 ? " " : "";

    switch (type_) {
        case Type::Null:   *out += "null"; break;
        case Type::Bool:   *out += bool_ ? "true" : "false"; break;
        case Type::Number: AppendNumber(number_, out); break;
        case Type::String: AppendEscaped(string_, out); break;
        case Type::Object: {
            if (object_.empty()) {
                *out += "{}";
                break;
            }
            *out += "{";
            *out += newline;
            bool first = true;
            for (const auto& kv : object_) {
                if (!first) {
                    *out += ",";
                    *out += newline;
                }
                first = false;
                *out += pad;
                AppendEscaped(kv.first, out);
                *out += ":";
                *out += space;
                kv.second.DumpTo(out, indent, depth + 1);
            }
            *out += newline;
            *out += close_pad;
            *out += "}";
            break;
        }
        case Type::Array: {
            if (array_.empty()) {
                *out += "[]";
                break;
            }
            *out += "[";
            *out += newline;
            bool first = true;
            for (const Value& v : array_) {
                if (!first) {
                    *out += ",";
                    *out += newline;
                }
                first = false;
                *out += pad;
                v.DumpTo(out, indent, depth + 1);
            }
            *out += newline;
            *out += close_pad;
            *out += "]";
            break;
        }
    }
}

bool Parse(const std::string& text, Value* out, std::string* error) {
    Parser parser(text, error);
    return parser.Run(out);
}

}  // namespace json
