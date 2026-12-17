#include "yad/json_view.hpp"

#include <cstdlib>
#include <cstring>

namespace yad::json {

namespace {

constexpr int kMaxDepth = 64;  // deeper nesting is malformed

const char *skipSpace(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    return p;
}

bool isDigit(char c) { return c >= '0' && c <= '9'; }

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// p at the opening quote; moves p past the closing one.
bool scanString(const char *&p, const char *end) {
    ++p;
    while (p < end) {
        const char c = *p;
        if (c == '"') {
            ++p;
            return true;
        }
        if (static_cast<unsigned char>(c) < 0x20) return false;
        if (c == '\\') {
            if (++p >= end) return false;
            switch (*p) {
                case '"': case '\\': case '/': case 'b': case 'f': case 'n': case 'r': case 't':
                    ++p;
                    break;
                case 'u':
                    if (end - p < 5) return false;
                    for (int i = 1; i <= 4; ++i) {
                        if (hexValue(p[i]) < 0) return false;
                    }
                    p += 5;
                    break;
                default:
                    return false;
            }
            continue;
        }
        ++p;
    }
    return false;
}

bool scanNumber(const char *&p, const char *end) {
    if (p < end && *p == '-') ++p;
    if (p >= end) return false;
    if (*p == '0') {
        ++p;
    } else if (isDigit(*p)) {
        while (p < end && isDigit(*p)) ++p;
    } else {
        return false;
    }
    if (p < end && *p == '.') {
        ++p;
        if (p >= end || !isDigit(*p)) return false;
        while (p < end && isDigit(*p)) ++p;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        ++p;
        if (p < end && (*p == '+' || *p == '-')) ++p;
        if (p >= end || !isDigit(*p)) return false;
        while (p < end && isDigit(*p)) ++p;
    }
    return true;
}

bool scanWord(const char *&p, const char *end, std::string_view word) {
    if (static_cast<size_t>(end - p) < word.size() || std::memcmp(p, word.data(), word.size()) != 0) return false;
    p += word.size();
    return true;
}

// Appends code point cp as UTF-8 to buf[n..cap); false when it does not fit.
bool putUtf8(char *buf, size_t cap, size_t &n, unsigned cp) {
    char tmp[4];
    size_t len;
    if (cp < 0x80) {
        tmp[0] = static_cast<char>(cp);
        len = 1;
    } else if (cp < 0x800) {
        tmp[0] = static_cast<char>(0xC0 | (cp >> 6));
        tmp[1] = static_cast<char>(0x80 | (cp & 0x3F));
        len = 2;
    } else if (cp < 0x10000) {
        tmp[0] = static_cast<char>(0xE0 | (cp >> 12));
        tmp[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        tmp[2] = static_cast<char>(0x80 | (cp & 0x3F));
        len = 3;
    } else {
        tmp[0] = static_cast<char>(0xF0 | (cp >> 18));
        tmp[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        tmp[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        tmp[3] = static_cast<char>(0x80 | (cp & 0x3F));
        len = 4;
    }
    if (n + len > cap) return false;
    std::memcpy(buf + n, tmp, len);
    n += len;
    return true;
}

unsigned hex4(const char *p) {
    unsigned v = 0;
    for (int i = 0; i < 4; ++i) v = (v << 4) | static_cast<unsigned>(hexValue(p[i]));
    return v;
}

}  // namespace

// Reads the value at p (after leading whitespace), sets out and moves p past it; false when it is
// malformed or nested deeper than kMaxDepth.
bool scan(const char *&p, const char *end, Value &out, int depth) {
    p = skipSpace(p, end);
    if (p >= end || depth > kMaxDepth) return false;
    const char *start = p;
    Type type;
    switch (*p) {
        case '"':
            if (!scanString(p, end)) return false;
            type = Type::String;
            break;
        case '{': {
            ++p;
            p = skipSpace(p, end);
            if (p < end && *p == '}') {
                ++p;
            } else {
                while (true) {
                    Value key, val;
                    if (!scan(p, end, key, depth + 1) || key.type_ != Type::String) return false;
                    p = skipSpace(p, end);
                    if (p >= end || *p != ':') return false;
                    ++p;
                    if (!scan(p, end, val, depth + 1)) return false;
                    p = skipSpace(p, end);
                    if (p >= end) return false;
                    if (*p == '}') {
                        ++p;
                        break;
                    }
                    if (*p != ',') return false;
                    ++p;
                }
            }
            type = Type::Object;
            break;
        }
        case '[': {
            ++p;
            p = skipSpace(p, end);
            if (p < end && *p == ']') {
                ++p;
            } else {
                while (true) {
                    Value val;
                    if (!scan(p, end, val, depth + 1)) return false;
                    p = skipSpace(p, end);
                    if (p >= end) return false;
                    if (*p == ']') {
                        ++p;
                        break;
                    }
                    if (*p != ',') return false;
                    ++p;
                }
            }
            type = Type::Array;
            break;
        }
        case 't':
            if (!scanWord(p, end, "true")) return false;
            type = Type::Bool;
            break;
        case 'f':
            if (!scanWord(p, end, "false")) return false;
            type = Type::Bool;
            break;
        case 'n':
            if (!scanWord(p, end, "null")) return false;
            type = Type::Null;
            break;
        default:
            if (!scanNumber(p, end)) return false;
            type = Type::Number;
            break;
    }
    out = Value(type, std::string_view(start, static_cast<size_t>(p - start)));
    return true;
}

Value parse(std::string_view text) {
    const char *p = text.data();
    const char *end = p + text.size();
    Value root;
    if (!scan(p, end, root, 0)) return {};
    if (skipSpace(p, end) != end) return {};  // something after the value
    return root;
}

double Value::number() const {
    if (type_ != Type::Number) return 0.0;
    char buf[64];
    const size_t n = raw_.size() < sizeof(buf) ? raw_.size() : sizeof(buf) - 1;
    std::memcpy(buf, raw_.data(), n);
    buf[n] = '\0';
    return std::strtod(buf, nullptr);
}

namespace {

// The next character of a string's text (p inside the quotes, before end), as UTF-8 in out;
// returns its length. A lone surrogate is U+FFFD.
size_t decodeNext(const char *&p, const char *end, char (&out)[4]) {
    if (*p != '\\') {
        out[0] = *p++;
        return 1;
    }
    ++p;
    const char e = *p++;
    switch (e) {
        case 'b': out[0] = '\b'; return 1;
        case 'f': out[0] = '\f'; return 1;
        case 'n': out[0] = '\n'; return 1;
        case 'r': out[0] = '\r'; return 1;
        case 't': out[0] = '\t'; return 1;
        case 'u': break;
        default: out[0] = e; return 1;  // " \ /
    }
    unsigned cp = hex4(p);
    p += 4;
    if (cp >= 0xD800 && cp < 0xE000) {
        // A pair (a high surrogate then a low one) is one code point: "😀".
        unsigned lo = 0;
        if (cp < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u') lo = hex4(p + 2);
        if (lo >= 0xDC00 && lo < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            p += 6;
        } else {
            cp = 0xFFFD;
        }
    }
    size_t n = 0;
    putUtf8(out, sizeof(out), n, cp);
    return n;
}

}  // namespace

std::string_view Value::text(char *buf, size_t cap) const {
    if (cap == 0) return {};
    buf[0] = '\0';
    if (type_ != Type::String) return {};
    const char *p = raw_.data() + 1;
    const char *end = raw_.data() + raw_.size() - 1;  // the closing quote
    const size_t room = cap - 1;
    size_t n = 0;
    while (p < end) {
        char ch[4];
        const size_t len = decodeNext(p, end, ch);
        if (len > room - n) break;  // cut before a character that does not fit whole
        std::memcpy(buf + n, ch, len);
        n += len;
    }
    buf[n] = '\0';
    return std::string_view(buf, n);
}

bool Value::equals(std::string_view s) const {
    if (type_ != Type::String) return false;
    const std::string_view inner = raw_.substr(1, raw_.size() - 2);
    if (inner.find('\\') == std::string_view::npos) return inner == s;
    const char *p = inner.data();
    const char *end = p + inner.size();
    size_t i = 0;
    while (p < end) {
        char ch[4];
        const size_t len = decodeNext(p, end, ch);
        if (len > s.size() - i || std::memcmp(ch, s.data() + i, len) != 0) return false;
        i += len;
    }
    return i == s.size();
}

namespace {

// The next member (key, value) or item (value) of the object or array whose inside is [p, end).
bool nextMember(const char *&p, const char *end, Value &key, Value &val) {
    p = skipSpace(p, end);
    if (p >= end) return false;
    if (!scan(p, end, key, 1) || !key.isString()) return false;
    p = skipSpace(p, end);
    if (p >= end || *p != ':') return false;
    ++p;
    if (!scan(p, end, val, 1)) return false;
    p = skipSpace(p, end);
    if (p < end && *p == ',') ++p;
    return true;
}

bool nextItem(const char *&p, const char *end, Value &val) {
    p = skipSpace(p, end);
    if (p >= end) return false;
    if (!scan(p, end, val, 1)) return false;
    p = skipSpace(p, end);
    if (p < end && *p == ',') ++p;
    return true;
}

}  // namespace

void Value::forEachMember(FunctionRef<void(const Value &, const Value &)> fn) const {
    if (type_ != Type::Object) return;
    const char *p = raw_.data() + 1;
    const char *end = raw_.data() + raw_.size() - 1;  // the closing brace
    Value key, val;
    while (nextMember(p, end, key, val)) fn(key, val);
}

void Value::forEachItem(FunctionRef<void(const Value &)> fn) const {
    if (type_ != Type::Array) return;
    const char *p = raw_.data() + 1;
    const char *end = raw_.data() + raw_.size() - 1;  // the closing bracket
    Value val;
    while (nextItem(p, end, val)) fn(val);
}

Value Value::get(std::string_view key) const {
    if (type_ != Type::Object) return {};
    const char *p = raw_.data() + 1;
    const char *end = raw_.data() + raw_.size() - 1;
    Value k, v;
    while (nextMember(p, end, k, v)) {
        if (k.equals(key)) return v;  // the first, as before
    }
    return {};
}

void appendString(std::string &out, std::string_view s) {
    static const char kHex[] = "0123456789abcdef";
    out.push_back('"');
    for (const char c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (u < 0x20) {
            const char esc[] = {'\\', 'u', '0', '0', kHex[u >> 4], kHex[u & 15]};
            out.append(esc, sizeof(esc));
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
}

}  // namespace yad::json
