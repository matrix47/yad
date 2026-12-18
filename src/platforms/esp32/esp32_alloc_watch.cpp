#include "esp32_alloc_watch.hpp"

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#if defined(ESP_PLATFORM) && defined(CONFIG_YAD_ALLOC_WATCH)

#include "esp_attr.h"
#include "esp_cpu_utils.h"
#include "esp_debug_helpers.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <new>

namespace yad::esp32allocwatch {

namespace {

constexpr int kDepth = 10;     // return addresses kept per site
constexpr int kSkip = 3;       // record(), the hook, heap_caps' own frame
constexpr size_t kSites = 64;  // a power of two

struct Site {
    uint32_t hash = 0;
    uint32_t pcs[kDepth] = {};
    uint8_t depth = 0;
    uint32_t count = 0;
    uint32_t bytes = 0;
    uint32_t minSize = 0;
    uint32_t maxSize = 0;
    uint32_t reported = 0;  // count at the last report
};

// Read by every task's allocations, on both cores; set once by start().
std::atomic<TaskHandle_t> s_task{nullptr};
// The rest is touched only by the watched task (the hook returns at once for any other).
bool s_inHook = false;
Site *s_sites = nullptr;  // kSites of them, made by start(): in PSRAM where there is some
Totals s_totals;
uint32_t s_reportedAllocs = 0;

// Out of line, in flash: only the watched task gets here, with the cache on.
__attribute__((noinline)) void record(size_t size) {
    uint32_t pcs[kDepth + kSkip] = {};
    int got = 0;
    esp_backtrace_frame_t frame = {};
    esp_backtrace_get_start(&frame.pc, &frame.sp, &frame.next_pc);
    while (got < kDepth + kSkip) {
        pcs[got++] = esp_cpu_process_stack_pc(frame.pc);
        if (frame.next_pc == 0 || !esp_backtrace_get_next_frame(&frame)) break;
    }
    const int skip = got > kSkip ? kSkip : 0;
    const int depth = got - skip;
    uint32_t h = 2166136261u;
    for (int i = 0; i < depth; ++i) h = (h ^ pcs[skip + i]) * 16777619u;

    ++s_totals.allocs;
    s_totals.bytes += static_cast<uint32_t>(size);
    for (size_t probe = 0; probe < kSites; ++probe) {
        Site &s = s_sites[(h + probe) & (kSites - 1)];
        if (s.count == 0) {
            s.hash = h;
            s.depth = static_cast<uint8_t>(depth);
            for (int i = 0; i < depth; ++i) s.pcs[i] = pcs[skip + i];
            s.minSize = s.maxSize = static_cast<uint32_t>(size);
            ++s_totals.sites;
        } else if (s.hash != h || s.depth != depth ||
                   !std::equal(s.pcs, s.pcs + depth, pcs + skip)) {
            continue;
        }
        ++s.count;
        s.bytes += static_cast<uint32_t>(size);
        if (size < s.minSize) s.minSize = static_cast<uint32_t>(size);
        if (size > s.maxSize) s.maxSize = static_cast<uint32_t>(size);
        return;
    }
    ++s_totals.lostSites;
}

}  // namespace

void start() {
    if (s_task.load(std::memory_order_relaxed) != nullptr) return;
    // record() runs in the watched task only, with the cache on: PSRAM is fine for the table.
    void *mem = heap_caps_calloc(kSites, sizeof(Site), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem == nullptr) mem = heap_caps_calloc(kSites, sizeof(Site), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (mem == nullptr) return;
    s_sites = new (mem) Site[kSites];
    s_task.store(xTaskGetCurrentTaskHandle(), std::memory_order_relaxed);
}

Totals totals() { return s_totals; }

void report(const char *tag) {
    if (s_sites == nullptr || s_totals.allocs == s_reportedAllocs) return;  // not started, or nothing new
    s_reportedAllocs = s_totals.allocs;
    ESP_LOGW(tag, "[alloc] dashboard task: %u allocs, %u B, %u sites%s", static_cast<unsigned>(s_totals.allocs),
             static_cast<unsigned>(s_totals.bytes), static_cast<unsigned>(s_totals.sites),
             s_totals.lostSites ? " (table full: some sites not kept)" : "");
    for (size_t i = 0; i < kSites; ++i) {
        Site &s = s_sites[i];
        if (s.count == s.reported) continue;
        char pcs[kDepth * 11 + 1];
        pcs[0] = '\0';
        int n = 0;
        for (int d = 0; d < s.depth; ++d) {
            n += std::snprintf(pcs + n, sizeof(pcs) - n, " 0x%08x", static_cast<unsigned>(s.pcs[d]));
        }
        ESP_LOGW(tag, "[alloc] +%u (x%u, %u B, %u..%u B):%s", static_cast<unsigned>(s.count - s.reported),
                 static_cast<unsigned>(s.count), static_cast<unsigned>(s.bytes), static_cast<unsigned>(s.minSize),
                 static_cast<unsigned>(s.maxSize), pcs);
        s.reported = s.count;
    }
}

}  // namespace yad::esp32allocwatch

// Called by heap_caps after every successful allocation, from any task or interrupt: kept to a
// few checks for anything but the watched task (in IRAM, as esp_heap_caps.h declares it).
extern "C" void esp_heap_trace_alloc_hook(void *ptr, size_t size, uint32_t caps) {
    (void)ptr;
    (void)caps;
    using namespace yad::esp32allocwatch;
    const TaskHandle_t watched = s_task.load(std::memory_order_relaxed);
    if (watched == nullptr || xPortInIsrContext()) return;
    // The task first: s_inHook belongs to the watched task alone.
    if (xTaskGetCurrentTaskHandle() != watched || s_inHook) return;
    s_inHook = true;
    record(size);
    s_inHook = false;
}

#else

namespace yad::esp32allocwatch {
void start() {}
Totals totals() { return {}; }
void report(const char *) {}
}  // namespace yad::esp32allocwatch

#endif
