// Card params holding a number as text ("60"): parsed from a view into the config, without heap.

#include "yad/config.hpp"

#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>

using namespace yad;

static int g_allocs = 0;
void *operator new(size_t n) {
    ++g_allocs;
    if (void *p = std::malloc(n)) return p;
    std::abort();
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }

static int g_failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++g_failures;
    }
}

static ParamValue text(std::string_view s) {
    ParamValue v;
    v.type = ParamValue::Type::String;
    v.sVal = s;
    return v;
}

int main() {
    const std::string tooLong(80, '9');
    const int before = g_allocs;

    check(text("60").asDouble() == 60.0 && text("60").asInt() == 60, "quoted number");
    check(text("-2.5").asDouble() == -2.5 && text("60.7").asInt() == 60, "fraction");
    check(text("1234567890.12345678901").asDouble() == 1234567890.12345678901, "longer than a short string");
    // The text is a view: what follows it in the config is not part of it.
    check(text(std::string_view("6055", 2)).asDouble() == 60.0, "view ends where it ends");
    check(text(std::string_view("6055", 2)).asInt() == 60, "view ends where it ends (int)");

    check(text("").asDouble(7.0) == 7.0 && text("").asInt(7) == 7, "empty: the fallback");
    check(text("auto").asDouble(7.0) == 7.0, "not a number: the fallback");
    check(text(tooLong).asDouble(7.0) == 7.0 && text(tooLong).asInt(7) == 7, "too long: the fallback");

    check(g_allocs == before, "no allocations");

    if (g_failures == 0) std::printf("param_value: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
