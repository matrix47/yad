// GpuPollGate: how often a GPU that can runtime-suspend is queried.

#include "../src/platforms/posix/gpu_poll_gate.hpp"

#include <cstdio>
#include <vector>

using yad::GpuPollGate;

static int g_failures = 0;

static void check(bool ok, const char *what) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

// Samples once a second for `seconds`; returns the seconds at which the GPU was queried.
static std::vector<int> run(GpuPollGate &gate, int from, int seconds, double util) {
    std::vector<int> queried;
    for (int s = from; s < from + seconds; ++s) {
        const uint64_t now = static_cast<uint64_t>(s) * 1000;
        if (!gate.mayQuery(now)) continue;
        gate.onQueried(util, now);
        queried.push_back(s);
    }
    return queried;
}

int main() {
    {
        GpuPollGate gate;
        check(run(gate, 100, 60, 50.0).size() == 60, "a busy GPU is queried every time");
    }
    {
        // Idle for 5 s, then left alone for 40 s, one query, 80 s, one query, 80 s, ...
        GpuPollGate gate;
        const std::vector<int> want = {100, 101, 102, 103, 104, 105, 145, 225, 305};
        check(run(gate, 100, 250, 2.0) == want, "an idle GPU is left alone for longer and longer");
        // Busy again at the next query: back to every second, and to the first quiet period after it.
        check(run(gate, 385, 10, 80.0).size() == 10, "load seen after a quiet period resumes polling");
        const std::vector<int> again = {395, 396, 397, 398, 399, 400, 440};
        check(run(gate, 395, 50, 0.0) == again, "idle after load starts over");
    }
    {
        GpuPollGate gate;
        run(gate, 100, 10, 0.0);
        check(!gate.mayQuery(110000), "quiet");
        gate.onSuspended();
        check(gate.mayQuery(111000), "a GPU that wakes up is queried at once");
    }
    {
        GpuPollGate gate;
        check(run(gate, 100, 30, -1.0).size() == 6, "failing queries back off too");
    }
    if (g_failures == 0) std::printf("gpu_poll_gate: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
