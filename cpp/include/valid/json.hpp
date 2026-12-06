// Minimal JSON for profiles, configuration and the JSON-lines log. The
// reader is strict RFC 8259 (no comments, no trailing commas), UTF-8
// passed through; the writer builds one flat or nested object per line.
// Dependency-free by design (spec 5.1: the appliance build needs only the
// DeckLink SDK).
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace valid::json {

class Value {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Value() = default;
    static Value null() { return Value(); }
    explicit Value(bool b) : type_(Type::Bool), bool_(b) {}
    explicit Value(double d) : type_(Type::Number), num_(d) {}
    explicit Value(std::string s) : type_(Type::String), str_(std::move(s)) {}
    static Value array(std::vector<Value> v) { Value x; x.type_ = Type::Array; x.arr_ = std::move(v); return x; }
    static Value object(std::map<std::string, Value> m) { Value x; x.type_ = Type::Object; x.obj_ = std::move(m); return x; }

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    double as_number() const;
    bool as_bool() const;
    const std::string& as_string() const;
    const std::vector<Value>& as_array() const;
    const std::map<std::string, Value>& as_object() const;

    // Object member, or nullptr if absent / not an object.
    const Value* find(std::string_view key) const;
    std::optional<double> number(std::string_view key) const;
    std::optional<std::string> string(std::string_view key) const;

private:
    Type type_ = Type::Null;
    bool bool_ = false;
    double num_ = 0;
    std::string str_;
    std::vector<Value> arr_;
    std::map<std::string, Value> obj_;
};

struct ParseError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

Value parse(std::string_view text);
Value parse_file(const std::string& path);

// A JSON string literal, quotes included.
std::string quote(std::string_view s);

// Builds one object, in insertion order: Object().add("a", 1).str().
// Numbers are written with a fixed number of decimals; non-finite numbers
// and empty optionals become null.
class Object {
public:
    Object& add(std::string_view key, std::string_view v);
    Object& add(std::string_view key, const char* v) { return add(key, std::string_view(v)); }
    Object& add(std::string_view key, const std::string& v) { return add(key, std::string_view(v)); }
    Object& add(std::string_view key, double v, int decimals = 6);
    Object& add(std::string_view key, std::optional<double> v, int decimals = 6);
    Object& add(std::string_view key, long long v);
    Object& add(std::string_view key, int v) { return add(key, static_cast<long long>(v)); }
    Object& add(std::string_view key, bool v);
    Object& add_null(std::string_view key);
    Object& add_raw(std::string_view key, std::string_view json);  // pre-built JSON
    std::string str() const { return "{" + body_ + "}"; }
private:
    void key(std::string_view k);
    std::string body_;
};

}  // namespace valid::json
