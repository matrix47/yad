#pragma once

#include <cstddef>
#include <cstdint>

// Counts the heap allocations one task makes (CONFIG_YAD_ALLOC_WATCH), by call site, in a fixed
// table: the dashboard task, whose loop should allocate nothing after startup. Without the
// option every function does nothing.

namespace yad::esp32allocwatch {

// Watches the calling task from now on.
void start();

struct Totals {
    uint32_t allocs = 0;
    uint32_t bytes = 0;
    uint32_t sites = 0;
    uint32_t lostSites = 0;  // allocations from sites past the table's room
};
Totals totals();

// Logs the totals and each call site whose count changed since the last report, as return
// addresses (decode with addr2line -pfiaC -e build/<app>.elf).
void report(const char *tag);

}  // namespace yad::esp32allocwatch
