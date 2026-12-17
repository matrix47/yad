#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "yad/function_ref.hpp"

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
    void forEachMember(FunctionRef<void(const Value &, const Value &)> fn) const;
    // fn(value) for each item of an array, in order.
    void forEachItem(FunctionRef<void(const Value &)> fn) const;

private:
    friend Value parse(std::string_view text);
    friend bool scan(const char *&p, const char *end, Value &out, int depth);  // json_view.cpp
    Value(Type t, std::string_view raw) : type_(t), raw_(raw) {}

    Type type_ = Type::Invalid;
    std::string_view raw_;
};

// The document's root value; Invalid when the text is not one well-formed JSON value.
Value parse(std::string_view text);

// Appends s as a JSON string (quotes and escapes) to out, which must have room: callers reserve
// 2 + 6 * s.size() at most.
void appendString(std::string &out, std::string_view s);

}  // namespace yad::json
