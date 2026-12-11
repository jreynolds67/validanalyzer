#include "valid/json.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace valid::json {

namespace {

void type_error(const char* want) { throw ParseError(std::string("json: value is not ") + want); }

class Parser {
public:
    explicit Parser(std::string_view s) : s_(s) {}

    Value document() {
        Value v = value();
        skip_ws();
        if (pos_ != s_.size()) fail("trailing characters");
        return v;
    }

private:
    std::string_view s_;
    std::size_t pos_ = 0;
    int depth_ = 0;

    [[noreturn]] void fail(const std::string& what) const {
        throw ParseError("json: " + what + " at offset " + std::to_string(pos_));
    }
    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' || s_[pos_] == '\r')) ++pos_;
    }
    char peek() {
        skip_ws();
        if (pos_ >= s_.size()) fail("unexpected end");
        return s_[pos_];
    }
    void expect(char c) {
        if (peek() != c) fail(std::string("expected '") + c + "'");
        ++pos_;
    }
    bool literal(std::string_view word) {
        if (s_.substr(pos_, word.size()) == word) { pos_ += word.size(); return true; }
        return false;
    }

    Value value() {
        if (++depth_ > 200) fail("nesting too deep");
        Value v;
        const char c = peek();
        if (c == '{') v = object();
        else if (c == '[') v = array();
        else if (c == '"') v = Value(string());
        else if (literal("true")) v = Value(true);
        else if (literal("false")) v = Value(false);
        else if (literal("null")) v = Value();
        else v = number();
        --depth_;
        return v;
    }

    Value object() {
        expect('{');
        std::map<std::string, Value> m;
        if (peek() == '}') { ++pos_; return Value::object(std::move(m)); }
        for (;;) {
            if (peek() != '"') fail("expected key");
            std::string key = string();
            expect(':');
            m[std::move(key)] = value();
            if (peek() == ',') { ++pos_; continue; }
            expect('}');
            return Value::object(std::move(m));
        }
    }

    Value array() {
        expect('[');
        std::vector<Value> v;
        if (peek() == ']') { ++pos_; return Value::array(std::move(v)); }
        for (;;) {
            v.push_back(value());
            if (peek() == ',') { ++pos_; continue; }
            expect(']');
            return Value::array(std::move(v));
        }
    }

    static void append_utf8(std::string& out, unsigned cp) {
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    unsigned hex4() {
        if (pos_ + 4 > s_.size()) fail("bad \\u escape");
        unsigned v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(c - 'A' + 10);
            else fail("bad hex digit");
        }
        return v;
    }

    std::string string() {
        expect('"');
        std::string out;
        while (true) {
            if (pos_ >= s_.size()) fail("unterminated string");
            const char c = s_[pos_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
            if (c != '\\') { out += c; continue; }
            if (pos_ >= s_.size()) fail("bad escape");
            const char e = s_[pos_++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    unsigned cp = hex4();
                    if (cp >= 0xD800 && cp < 0xDC00) {
                        if (!(literal("\\u"))) fail("lone surrogate");
                        const unsigned lo = hex4();
                        if (lo < 0xDC00 || lo >= 0xE000) fail("bad surrogate pair");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: fail("bad escape");
            }
        }
    }

    Value number() {
        const std::size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) fail("unexpected character");
        if (s_[pos_] == '0') ++pos_;
        else while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) fail("bad number");
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) fail("bad exponent");
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        // strtod is locale-sensitive only for the decimal point; the C
        // locale is the default for this process and is never changed.
        const std::string tok(s_.substr(start, pos_ - start));
        return Value(std::strtod(tok.c_str(), nullptr));
    }
};

}  // namespace

double Value::as_number() const { if (type_ != Type::Number) type_error("a number"); return num_; }
bool Value::as_bool() const { if (type_ != Type::Bool) type_error("a boolean"); return bool_; }
const std::string& Value::as_string() const { if (type_ != Type::String) type_error("a string"); return str_; }
const std::vector<Value>& Value::as_array() const { if (type_ != Type::Array) type_error("an array"); return arr_; }
const std::map<std::string, Value>& Value::as_object() const { if (type_ != Type::Object) type_error("an object"); return obj_; }

const Value* Value::find(std::string_view key) const {
    if (type_ != Type::Object) return nullptr;
    const auto it = obj_.find(std::string(key));
    return it == obj_.end() ? nullptr : &it->second;
}

std::optional<double> Value::number(std::string_view key) const {
    const Value* v = find(key);
    if (!v || !v->is_number()) return std::nullopt;
    return v->num_;
}

std::optional<std::string> Value::string(std::string_view key) const {
    const Value* v = find(key);
    if (!v || !v->is_string()) return std::nullopt;
    return v->str_;
}

Value parse(std::string_view text) { return Parser(text).document(); }

Value parse_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw ParseError("json: cannot open " + path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return parse(ss.str());
}

std::string quote(std::string_view s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out + "\"";
}

void Object::key(std::string_view k) {
    if (!body_.empty()) body_ += ',';
    body_ += quote(k);
    body_ += ':';
}

Object& Object::add(std::string_view k, std::string_view v) { key(k); body_ += quote(v); return *this; }

Object& Object::add(std::string_view k, double v, int decimals) {
    key(k);
    if (!std::isfinite(v)) { body_ += "null"; return *this; }
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f", decimals, v);
    body_ += buf;
    return *this;
}

Object& Object::add(std::string_view k, std::optional<double> v, int decimals) {
    if (!v) return add_null(k);
    return add(k, *v, decimals);
}

Object& Object::add(std::string_view k, long long v) { key(k); body_ += std::to_string(v); return *this; }
Object& Object::add(std::string_view k, bool v) { key(k); body_ += v ? "true" : "false"; return *this; }
Object& Object::add_null(std::string_view k) { key(k); body_ += "null"; return *this; }
Object& Object::add_raw(std::string_view k, std::string_view j) { key(k); body_ += j; return *this; }

}  // namespace valid::json
