#pragma once

#include <cstddef>
#include <string_view>

// A JSON reader that walks the text in place: no tree, no token array, no allocation, however big
// the document. parse() checks the whole document once; a Value is then a view of one value's
// text, and get() / forEachMember() / forEachItem() scan it again when asked.

namespace yad::json {

enum class Type : unsigned char { Invalid, Null, Bool, Number, String, Object, Array };

class Value {
public:
    Value() = default;

    Type type() const { return type_; }
    bool valid() const { return type_ != Type::Invalid; }
    bool isObject() const { return type_ == Type::Object; }
    bool isArray() const { return type_ == Type::Array; }
    bool isString() const { return type_ == Type::String; }
    bool isNumber() const { return type_ == Type::Number; }
    bool isBool() const { return type_ == Type::Bool; }
    bool isTrue() const { return type_ == Type::Bool && raw_.size() == 4; }

    // The value's text as it is in the document (a string with its quotes and escapes).
    std::string_view raw() const { return raw_; }
    // A number's value; 0 for anything else.
    double number() const;
    // A string's text, unescaped into buf (cut to fit, NUL-terminated); empty for anything else.
    std::string_view text(char *buf, size_t n) const;
    template <size_t N>
    std::string_view text(char (&buf)[N]) const {
        return text(buf, N);
    }
    // True when this is a string whose text is s.
    bool equals(std::string_view s) const;

    // An object's member; Invalid when there is none (or this is no object).
    Value get(std::string_view key) const;
    // fn(key, value) for each member of an object, in order; key is a String value.
    template <typename Fn>
    void forEachMember(Fn &&fn) const;
    // fn(value) for each item of an array, in order.
    template <typename Fn>
    void forEachItem(Fn &&fn) const;

private:
    friend Value parse(std::string_view text);
    friend bool scan(const char *&p, const char *end, Value &out, int depth);
    Value(Type t, std::string_view raw) : type_(t), raw_(raw) {}

    Type type_ = Type::Invalid;
    std::string_view raw_;
};

// The document's root value; Invalid when the text is not one well-formed JSON value.
Value parse(std::string_view text);

// Reads the value at p (after leading whitespace), sets out and moves p past it; false when it is
// malformed or nested deeper than kMaxDepth.
constexpr int kMaxDepth = 64;
bool scan(const char *&p, const char *end, Value &out, int depth);
const char *skipSpace(const char *p, const char *end);

template <typename Fn>
void Value::forEachMember(Fn &&fn) const {
    if (type_ != Type::Object) return;
    const char *p = raw_.data() + 1;
    const char *end = raw_.data() + raw_.size() - 1;  // the closing brace
    while (true) {
        p = skipSpace(p, end);
        if (p >= end) return;
        Value key, val;
        if (!scan(p, end, key, 1) || !key.isString()) return;
        p = skipSpace(p, end);
        if (p >= end || *p != ':') return;
        ++p;
        if (!scan(p, end, val, 1)) return;
        fn(key, val);
        p = skipSpace(p, end);
        if (p < end && *p == ',') ++p;
    }
}

template <typename Fn>
void Value::forEachItem(Fn &&fn) const {
    if (type_ != Type::Array) return;
    const char *p = raw_.data() + 1;
    const char *end = raw_.data() + raw_.size() - 1;  // the closing bracket
    while (true) {
        p = skipSpace(p, end);
        if (p >= end) return;
        Value val;
        if (!scan(p, end, val, 1)) return;
        fn(val);
        p = skipSpace(p, end);
        if (p < end && *p == ',') ++p;
    }
}

// Appends s as a JSON string (quotes and escapes) to out, which must have room: callers reserve
// 2 + 6 * s.size() at most. Templated on the buffer (std::string, or anything with push_back).
template <typename Out>
void appendString(Out &out, std::string_view s) {
    static const char kHex[] = "0123456789abcdef";
    out.push_back('"');
    for (const char c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (u < 0x20) {
            out.push_back('\\');
            out.push_back('u');
            out.push_back('0');
            out.push_back('0');
            out.push_back(kHex[u >> 4]);
            out.push_back(kHex[u & 15]);
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
}

}  // namespace yad::json
