// Minimal JSON reader for profiles and configuration. Read-only, strict
// RFC 8259 (no comments, no trailing commas), UTF-8 passed through.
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

}  // namespace valid::json
