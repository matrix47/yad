#include "alloc_stats.hpp"

#include <dlfcn.h>
#include <execinfo.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <new>
#include <string>
#include <vector>

#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__)
#define YAD_HOOK_MALLOC 1
// glibc's own allocator, under the malloc family this file replaces (see the end).
extern "C" {
void *__libc_malloc(size_t);
void *__libc_calloc(size_t, size_t);
void *__libc_realloc(void *, size_t);
void *__libc_memalign(size_t, size_t);
void __libc_free(void *);
}
#define YAD_RAW_MALLOC(n) __libc_malloc(n)
#define YAD_RAW_MEMALIGN(a, n) __libc_memalign((a), (n))
#else
// Without glibc, or under AddressSanitizer (which owns malloc): operator new only.
#define YAD_RAW_MALLOC(n) std::malloc(n)
#endif

namespace allocstats {

namespace {

thread_local bool t_counting = false;  // this thread is the one being measured
thread_local bool t_inHook = false;    // inside the hook: allocations made by backtrace() itself
thread_local Phase t_phase = Phase::Idle;

bool g_recordSites = false;
PhaseTotals g_totals[static_cast<int>(Phase::Count)];

// Call sites: the raw return addresses of each allocation, in a fixed table so that recording
// allocates nothing. Symbolized only when printed.
// Nothing skipped: with optimization the hooks are inlined into malloc / operator new, so a fixed
// skip would drop the caller. Printing shows yad's frames only, which leaves the hooks out.
constexpr int kDepth = 16;
constexpr int kSkip = 0;
struct Site {
    uint64_t hash = 0;
    Phase phase = Phase::Idle;
    int depth = 0;
    void *pcs[kDepth] = {};
    uint64_t allocs = 0;
    uint64_t bytes = 0;
};
constexpr size_t kSiteSlots = 16384;
Site g_sites[kSiteSlots];
uint64_t g_sitesDropped = 0;

void recordSite(Phase phase, size_t n) {
    void *frames[kDepth + kSkip];
    const int got = ::backtrace(frames, kDepth + kSkip);
    const int depth = std::max(0, got - kSkip);
    uint64_t h = 1469598103934665603ULL ^ static_cast<uint64_t>(phase);
    for (int i = 0; i < depth; ++i) {
        h ^= reinterpret_cast<uintptr_t>(frames[kSkip + i]);
        h *= 1099511628211ULL;
    }
    for (size_t probe = 0; probe < kSiteSlots; ++probe) {
        Site &s = g_sites[(h + probe) % kSiteSlots];
        if (s.allocs == 0) {
            s.hash = h;
            s.phase = phase;
            s.depth = depth;
            std::memcpy(s.pcs, frames + kSkip, sizeof(void *) * depth);
        } else if (s.hash != h || s.phase != phase) {
            continue;
        }
        ++s.allocs;
        s.bytes += n;
        return;
    }
    ++g_sitesDropped;
}

void count(size_t n) {
    if (!t_counting || t_inHook) return;
    t_inHook = true;
    const int savedErrno = errno;  // backtrace() may set it; the allocation must not
    PhaseTotals &t = g_totals[static_cast<int>(t_phase)];
    ++t.allocs;
    t.bytes += n;
    if (g_recordSites) recordSite(t_phase, n);
    errno = savedErrno;
    t_inHook = false;
}

}  // namespace

void *allocate(size_t n) {
    count(n);
    if (void *p = YAD_RAW_MALLOC(n ? n : 1)) return p;
    throw std::bad_alloc();
}

void *allocateAligned(size_t n, std::align_val_t al) {
    count(n);
    const size_t a = std::max(sizeof(void *), static_cast<size_t>(al));
#if defined(YAD_HOOK_MALLOC)
    if (void *p = YAD_RAW_MEMALIGN(a, n ? n : 1)) return p;
    throw std::bad_alloc();
#else
    void *p = nullptr;
    if (::posix_memalign(&p, a, n ? n : 1) != 0) throw std::bad_alloc();
    return p;
#endif
}

void countRaw(size_t n) { count(n); }

const char *phaseName(Phase p) {
    switch (p) {
        case Phase::Idle: return "idle";
        case Phase::Step: return "step (exporters, HA)";
        case Phase::Frame: return "frame (snapshot, cards)";
        case Phase::Render: return "render (strips)";
        case Phase::PageSwitch: return "page switch";
        case Phase::Tap: return "tap";
        case Phase::LocalSensors: return "local sensors (desktop)";
        case Phase::PipeWire: return "PipeWire (desktop)";
        case Phase::Count: break;
    }
    return "?";
}

void start(bool recordSites) {
    void *warm[4];
    ::backtrace(warm, 4);  // the first call loads libgcc_s, which allocates
    g_recordSites = recordSites;
    resetWindow();
    t_counting = true;
}

void stop() { t_counting = false; }

void resetWindow() {
    for (auto &t : g_totals) t = PhaseTotals{};
    for (auto &s : g_sites) s = Site{};
    g_sitesDropped = 0;
}

PhaseTotals totals(Phase p) { return g_totals[static_cast<int>(p)]; }

Scope::Scope(Phase p) : prev_(t_phase) { t_phase = p; }
Scope::~Scope() { t_phase = prev_; }

void printSites(int top) {
    if (!g_recordSites) return;
    const bool was = t_counting;
    t_counting = false;

    // Frames inside this executable (yad is linked in statically) get symbolized; the rest
    // (libstdc++, libc) are skipped.
    Dl_info self{};
    ::dladdr(reinterpret_cast<void *>(&printSites), &self);
    const uintptr_t exeBase = reinterpret_cast<uintptr_t>(self.dli_fbase);
    std::map<void *, uintptr_t> offsets;  // pc -> offset in the executable
    for (const Site &s : g_sites) {
        for (int i = 0; s.allocs && i < s.depth; ++i) {
            if (offsets.count(s.pcs[i])) continue;
            Dl_info di{};
            if (::dladdr(s.pcs[i], &di) && reinterpret_cast<uintptr_t>(di.dli_fbase) == exeBase) {
                // A return address points after the call; -1 lands on the call's line.
                offsets[s.pcs[i]] = reinterpret_cast<uintptr_t>(s.pcs[i]) - exeBase - 1;
            } else {
                offsets[s.pcs[i]] = 0;
            }
        }
    }

    // addr2line -i lists the inline chain of each address, innermost first.
    std::map<uintptr_t, std::vector<std::pair<std::string, std::string>>> frames;  // offset -> (function, file:line)
    {
        std::vector<uintptr_t> batch;
        auto flush = [&]() {
            if (batch.empty()) return;
            std::string cmd = std::string("addr2line -a -C -f -i -e ") + self.dli_fname;
            char hex[32];
            for (uintptr_t off : batch) {
                std::snprintf(hex, sizeof(hex), " 0x%zx", static_cast<size_t>(off));
                cmd += hex;
            }
            if (FILE *fp = ::popen(cmd.c_str(), "r")) {
                char line[4096];
                uintptr_t cur = 0;
                std::string func;
                bool wantFunc = true;
                while (std::fgets(line, sizeof(line), fp)) {
                    std::string l(line);
                    while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
                    if (l.rfind("0x", 0) == 0) {
                        cur = std::strtoull(l.c_str(), nullptr, 16);
                        wantFunc = true;
                    } else if (wantFunc) {
                        func = l;
                        wantFunc = false;
                    } else {
                        frames[cur].emplace_back(func, l);
                        wantFunc = true;
                    }
                }
                ::pclose(fp);
            }
            batch.clear();
        };
        for (const auto &[pc, off] : offsets) {
            if (!off) continue;
            batch.push_back(off);
            if (batch.size() >= 200) flush();
        }
        flush();
    }

    // A site is the innermost frame in yad's own sources (not the standard library).
    auto isYad = [](const std::string &loc) {
        return loc.find(YAD_SOURCE_DIR "/src/") == 0 || loc.find(YAD_SOURCE_DIR "/include/") == 0;
    };
    auto shorten = [](std::string loc) {
        const std::string root = YAD_SOURCE_DIR "/";
        if (loc.compare(0, root.size(), root) == 0) loc.erase(0, root.size());
        const size_t disc = loc.find(" (discriminator");
        if (disc != std::string::npos) loc.erase(disc);
        return loc;
    };
    auto shortFunc = [](std::string f) {
        const size_t paren = f.find('(');
        if (paren != std::string::npos) f.erase(paren);
        if (f.size() > 60) f = f.substr(0, 57) + "...";
        return f;
    };

    struct Agg {
        uint64_t allocs = 0, bytes = 0;
    };
    std::map<std::pair<int, std::string>, Agg> agg;
    for (const Site &s : g_sites) {
        if (!s.allocs) continue;
        std::string label = "(no yad frame)";
        for (int i = 0; i < s.depth && label[0] == '('; ++i) {
            auto f = frames.find(offsets[s.pcs[i]]);
            if (f == frames.end()) continue;
            for (const auto &[func, loc] : f->second) {
                if (isYad(loc)) {
                    label = shorten(loc) + "  " + shortFunc(func);
                    break;
                }
            }
        }
        Agg &a = agg[{static_cast<int>(s.phase), label}];
        a.allocs += s.allocs;
        a.bytes += s.bytes;
    }

    for (int p = 0; p < static_cast<int>(Phase::Count); ++p) {
        std::vector<std::pair<std::string, Agg>> rows;
        for (const auto &[key, a] : agg) {
            if (key.first == p) rows.emplace_back(key.second, a);
        }
        if (rows.empty()) continue;
        std::sort(rows.begin(), rows.end(), [](const auto &x, const auto &y) { return x.second.allocs > y.second.allocs; });
        std::printf("\n%s: top call sites\n", phaseName(static_cast<Phase>(p)));
        for (int i = 0; i < static_cast<int>(rows.size()) && i < top; ++i) {
            std::printf("  %7llu allocs %9llu B  %s\n", static_cast<unsigned long long>(rows[i].second.allocs),
                        static_cast<unsigned long long>(rows[i].second.bytes), rows[i].first.c_str());
        }
    }
    if (g_sitesDropped) std::printf("\n(%llu allocations had no free site slot)\n", static_cast<unsigned long long>(g_sitesDropped));
    t_counting = was;
}

namespace {

class LocalSysCounted : public yad::ILocalSysProvider {
public:
    explicit LocalSysCounted(std::unique_ptr<yad::ILocalSysProvider> inner) : inner_(std::move(inner)) {}
    void sample(yad::Snapshot &out) override {
        Scope s(Phase::LocalSensors);
        inner_->sample(out);
    }
    void setDiskSums(const std::vector<yad::DiskSum> &sums) override { inner_->setDiskSums(sums); }

private:
    std::unique_ptr<yad::ILocalSysProvider> inner_;
};

class PipeWireCounted : public yad::IPipeWireProvider {
public:
    explicit PipeWireCounted(std::unique_ptr<yad::IPipeWireProvider> inner) : inner_(std::move(inner)) {}
    yad::PipeWireErrorCounts queryErrors(std::string_view outMatch, std::string_view inMatch) override {
        Scope s(Phase::PipeWire);
        return inner_->queryErrors(outMatch, inMatch);
    }
    void resetErrors(std::string_view outMatch, std::string_view inMatch) override {
        Scope s(Phase::PipeWire);
        inner_->resetErrors(outMatch, inMatch);
    }

private:
    std::unique_ptr<yad::IPipeWireProvider> inner_;
};

}  // namespace

std::unique_ptr<yad::ILocalSysProvider> Platform::createLocalSysProvider() {
    auto inner = yad::PosixPlatform::createLocalSysProvider();
    if (!inner) return nullptr;
    return std::make_unique<LocalSysCounted>(std::move(inner));
}

std::unique_ptr<yad::IPipeWireProvider> Platform::createPipeWireProvider() {
    auto inner = yad::PosixPlatform::createPipeWireProvider();
    if (!inner) return nullptr;
    return std::make_unique<PipeWireCounted>(std::move(inner));
}

}  // namespace allocstats

// The executable's global allocation functions: count, then malloc.
void *operator new(size_t n) { return allocstats::allocate(n); }
void *operator new[](size_t n) { return allocstats::allocate(n); }
void *operator new(size_t n, const std::nothrow_t &) noexcept {
    try {
        return allocstats::allocate(n);
    } catch (...) {
        return nullptr;
    }
}
void *operator new[](size_t n, const std::nothrow_t &t) noexcept { return operator new(n, t); }
void *operator new(size_t n, std::align_val_t al) { return allocstats::allocateAligned(n, al); }
void *operator new[](size_t n, std::align_val_t al) { return allocstats::allocateAligned(n, al); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }
void operator delete[](void *p, size_t) noexcept { std::free(p); }
void operator delete(void *p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void *p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void *p, size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void *p, size_t, std::align_val_t) noexcept { std::free(p); }

#if defined(YAD_HOOK_MALLOC)
// The C allocation functions too: C libraries (cJSON, zlib) and libc itself (getaddrinfo,
// opendir, ...) allocate with malloc, not operator new.
extern "C" {
void *malloc(size_t n) {
    allocstats::countRaw(n);
    return __libc_malloc(n);
}
void *calloc(size_t count, size_t size) {
    allocstats::countRaw(size != 0 && count > SIZE_MAX / size ? SIZE_MAX : count * size);
    return __libc_calloc(count, size);
}
void *realloc(void *p, size_t n) {
    if (n) allocstats::countRaw(n);
    return __libc_realloc(p, n);
}
void free(void *p) { __libc_free(p); }
int posix_memalign(void **out, size_t align, size_t n) {
    if (align < sizeof(void *) || (align & (align - 1)) != 0) return EINVAL;
    allocstats::countRaw(n);
    void *p = __libc_memalign(align, n);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}
void *aligned_alloc(size_t align, size_t n) {
    allocstats::countRaw(n);
    return __libc_memalign(align, n);
}
void *memalign(size_t align, size_t n) {
    allocstats::countRaw(n);
    return __libc_memalign(align, n);
}
}
#endif
