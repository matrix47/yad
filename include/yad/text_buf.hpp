#pragma once

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string_view>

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
        std::memmove(s, v.data(), n);
        s[n] = '\0';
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

}  // namespace yad
