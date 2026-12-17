#include "yad/json_view.hpp"

#include <cstdlib>
#include <cstring>

namespace yad::json {

const char *skipSpace(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    return p;
}

namespace {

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

std::string_view Value::text(char *buf, size_t cap) const {
    if (cap == 0) return {};
    buf[0] = '\0';
    if (type_ != Type::String) return {};
    const char *p = raw_.data() + 1;
    const char *end = raw_.data() + raw_.size() - 1;  // the closing quote
    const size_t room = cap - 1;
    size_t n = 0;
    while (p < end) {
        if (*p != '\\') {
            if (n == room) break;
            buf[n++] = *p++;
            continue;
        }
        ++p;
        const char e = *p++;
        char c = 0;
        switch (e) {
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                unsigned cp = hex4(p);
                p += 4;
                // A surrogate pair: 😀
                if (cp >= 0xD800 && cp < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                    const unsigned lo = hex4(p + 2);
                    if (lo >= 0xDC00 && lo < 0xE000) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                }
                if (!putUtf8(buf, room, n, cp)) {
                    buf[n] = '\0';
                    return std::string_view(buf, n);
                }
                continue;
            }
            default: c = e; break;  // " \ /
        }
        if (n == room) break;
        buf[n++] = c;
    }
    buf[n] = '\0';
    return std::string_view(buf, n);
}

bool Value::equals(std::string_view s) const {
    if (type_ != Type::String) return false;
    const std::string_view inner = raw_.substr(1, raw_.size() - 2);
    if (inner.find('\\') == std::string_view::npos) return inner == s;
    char buf[256];
    if (s.size() >= sizeof(buf)) return false;
    return text(buf) == s;
}

Value Value::get(std::string_view key) const {
    Value found;
    bool done = false;
    forEachMember([&](const Value &k, const Value &v) {
        if (!done && k.equals(key)) {
            found = v;
            done = true;
        }
    });
    return found;
}

}  // namespace yad::json
