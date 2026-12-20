#pragma once

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "yad/function_ref.hpp"

namespace yad {

// Text in a fixed buffer, cut if it does not fit: for strings that change at runtime (card text,
// status and error messages), so writing them allocates nothing.
template <size_t N>
struct TextBuf {
    char s[N] = {};

    bool empty() const { return s[0] == '\0'; }
    void clear() { s[0] = '\0'; }
    const char *c_str() const { return s; }
    std::string_view view() const { return s; }
    size_t size() const { return std::strlen(s); }
    void set(std::string_view v) {
        const size_t n = std::min(v.size(), N - 1);
        if (n > 0) std::memmove(s, v.data(), n);
        s[n] = '\0';
    }
    // Sets it to v when v fits whole (a cut name would make a wrong key); false otherwise.
    bool trySet(std::string_view v) {
        if (v.size() >= N) return false;
        set(v);
        return true;
    }
    TextBuf &operator=(std::string_view v) {
        set(v);
        return *this;
    }
    TextBuf &operator=(const char *v) {
        set(v ? std::string_view(v) : std::string_view());
        return *this;
    }
    bool operator==(std::string_view v) const { return view() == v; }
    bool operator!=(std::string_view v) const { return view() != v; }
    void format(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(s, N, fmt, ap);
        va_end(ap);
    }
    void appendf(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
        const size_t used = size();
        if (used + 1 >= N) return;
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(s + used, N - used, fmt, ap);
        va_end(ap);
    }
};

// s without leading and trailing whitespace.
inline std::string_view trimView(std::string_view s) {
    auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    return s;
}

// ASCII case-insensitive comparisons.
inline char lowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
inline bool equalsNoCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (lowerAscii(a[i]) != lowerAscii(b[i])) return false;
    }
    return true;
}
inline bool containsNoCase(std::string_view hay, std::string_view needle) {
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        if (equalsNoCase(hay.substr(i, needle.size()), needle)) return true;
    }
    return false;
}

// fn(item) for each item of a list split at any of seps ("a + b, c"), trimmed; empty ones skipped.
inline void forEachSplit(std::string_view s, std::string_view seps, FunctionRef<void(std::string_view)> fn) {
    size_t pos = 0;
    while (pos <= s.size()) {
        const size_t sep = s.find_first_of(seps, pos);
        const std::string_view item =
            trimView(s.substr(pos, sep == std::string_view::npos ? std::string_view::npos : sep - pos));
        if (!item.empty()) fn(item);
        if (sep == std::string_view::npos) break;
        pos = sep + 1;
    }
}

// A snapshot key assembled from parts in a fixed buffer, so building one allocates nothing. A key
// that does not fit is no key: view() is empty (and an empty key is never stored). The length
// counts past an overflow, so a base taken after one (size()) stays overflowed when resized back.
template <size_t N = 256>
class KeyBuf {
public:
    KeyBuf() = default;
    explicit KeyBuf(std::string_view a, std::string_view b = {}, std::string_view c = {}, std::string_view d = {}) {
        *this << a << b << c << d;
    }
    KeyBuf &operator<<(std::string_view part) {
        if (n_ <= N && part.size() <= N - n_) {
            if (!part.empty()) std::memcpy(buf_ + n_, part.data(), part.size());
            n_ += part.size();
        } else {
            n_ = N + 1;
        }
        return *this;
    }
    // The parts alone, after clearing.
    KeyBuf &set(std::string_view a, std::string_view b = {}, std::string_view c = {}, std::string_view d = {}) {
        n_ = 0;
        return *this << a << b << c << d;
    }
    std::string_view view() const { return n_ <= N ? std::string_view(buf_, n_) : std::string_view(); }
    size_t size() const { return n_; }
    bool ok() const { return n_ <= N; }  // everything fit
    void resize(size_t n) { n_ = std::min(n, n_); }
    // The key with a suffix, leaving size() as it was.
    std::string_view operator()(std::string_view suffix) {
        if (n_ > N || suffix.size() > N - n_) return {};
        if (!suffix.empty()) std::memcpy(buf_ + n_, suffix.data(), suffix.size());
        return std::string_view(buf_, n_ + suffix.size());
    }

private:
    char buf_[N];
    size_t n_ = 0;
};

}  // namespace yad
