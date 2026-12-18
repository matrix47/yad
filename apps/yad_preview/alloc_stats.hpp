#pragma once

// Heap allocation counting for yad_preview --alloc-stats: replaces the global operator new and
// delete of this executable (and, with glibc, malloc and friends, which C libraries and libc
// use), and counts what the main thread allocates, per phase of the
// device loop. The goal is a yad that allocates nothing after initialization; this measures how
// far it is from that, and (with call sites on) where the allocations come from.

#include "yad/posix_platform.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace allocstats {

enum class Phase : uint8_t {
    Idle,          // outside the phases below (initialization, the loop itself)
    Step,          // YadEngine::step: exporter HTTP and parsing, Home Assistant
    Frame,         // YadEngine::beginFrame: snapshot commits, card values (prepareFrame)
    Render,        // YadEngine::renderStrip for every strip of a frame
    PageSwitch,    // nextPage() and the frame drawn right after it
    Tap,           // taps on a grid over the screen (page switcher, tap actions, app requests)
    LocalSensors,  // the desktop-only local provider (inside Frame; counted apart)
    PipeWire,      // the desktop-only PipeWire provider (inside Frame or Render)
    Count
};

const char *phaseName(Phase p);

// Counting covers the calling thread only (other threads, e.g. PipeWire's loop, are ignored).
void start(bool recordSites);
void stop();

// Sets the phase for the calling scope.
class Scope {
public:
    explicit Scope(Phase p);
    ~Scope();
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;

private:
    Phase prev_;
};

struct PhaseTotals {
    uint64_t allocs = 0;
    uint64_t bytes = 0;
};

// Totals in the current window.
PhaseTotals totals(Phase p);
// Starts a new measurement window: totals and call sites from here on (start() keeps running).
void resetWindow();

// The `top` call sites with the most allocations in the window, per phase, symbolized with
// addr2line (file:line, function). Only with start(true).
void printSites(int top);

// A PosixPlatform whose local and PipeWire providers count as their own phases.
class Platform : public yad::PosixPlatform {
public:
    using yad::PosixPlatform::PosixPlatform;
    std::unique_ptr<yad::ILocalSysProvider> createLocalSysProvider() override;
    std::unique_ptr<yad::IPipeWireProvider> createPipeWireProvider() override;
};

}  // namespace allocstats
