// A small JSON reader and writer, for the simulator's machine interface.
//
// The simulator reads a configuration as JSON and writes its results as JSON,
// so that a program on the other side -- a Python client, and through it an
// agent -- can drive it without parsing prose. That is the whole reason this
// file exists, and it is why it has no dependencies: the ground has to build
// anywhere with a C++17 compiler and nothing else.
//
// It covers the subset a configuration needs: objects, arrays, strings,
// numbers, booleans and null. Not a general JSON library -- no unicode escapes
// beyond the simple ones, no exponent-free guarantees about round-tripping
// every double. Enough to be exact about the values this simulator takes and
// returns, and small enough to read in one sitting.
#ifndef JSON_H
#define JSON_H

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace json {

class Value;
using Object = std::map<std::string, Value>;
using Array = std::vector<Value>;

class Value {
  public:
    enum class Type { Null, Bool, Number, String, Object, Array };

    Value() : type_(Type::Null) {}
    Value(bool b) : type_(Type::Bool), bool_(b) {}
    Value(double n) : type_(Type::Number), number_(n) {}
    Value(std::uint64_t n) : type_(Type::Number), number_(static_cast<double>(n)) {}
    Value(int n) : type_(Type::Number), number_(static_cast<double>(n)) {}
    Value(const char* s) : type_(Type::String), string_(s) {}
    Value(std::string s) : type_(Type::String), string_(std::move(s)) {}
    Value(Object o) : type_(Type::Object), object_(std::move(o)) {}
    Value(Array a) : type_(Type::Array), array_(std::move(a)) {}

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_string() const { return type_ == Type::String; }
    bool is_object() const { return type_ == Type::Object; }
    bool is_array() const { return type_ == Type::Array; }

    bool AsBool(bool fallback = false) const {
        return type_ == Type::Bool ? bool_ : fallback;
    }
    double AsNumber(double fallback = 0.0) const {
        return type_ == Type::Number ? number_ : fallback;
    }
    std::string AsString(const std::string& fallback = "") const {
        return type_ == Type::String ? string_ : fallback;
    }
    const Object& AsObject() const { return object_; }
    const Array& AsArray() const { return array_; }

    // Object member access. Returns a null Value when absent or not an object,
    // so a config may leave anything out and take the default.
    const Value& operator[](const std::string& key) const;
    bool Has(const std::string& key) const;

    // Object building.
    void Set(const std::string& key, Value value) { object_[key] = std::move(value); }
    void Push(Value value) { array_.push_back(std::move(value)); }

    static Value NewObject() {
        Value v;
        v.type_ = Type::Object;
        return v;
    }
    static Value NewArray() {
        Value v;
        v.type_ = Type::Array;
        return v;
    }

    // Serialises. indent 0 puts it on one line.
    std::string Dump(int indent = 2) const;

  private:
    void DumpTo(std::string* out, int indent, int depth) const;

    Type type_;
    bool bool_ = false;
    double number_ = 0.0;
    std::string string_;
    Object object_;
    Array array_;
};

// Parses text. On failure returns false and puts the reason, with the offset,
// in *error.
bool Parse(const std::string& text, Value* out, std::string* error);

}  // namespace json

#endif  // JSON_H
