#pragma once

#include <algorithm>
#include <cstdint>

namespace yad {

// When to query a GPU that the kernel can runtime-suspend (NVIDIA RTD3 on hybrid laptops).
//
// A suspended GPU must not be queried: nvmlInit() and most NVML calls wake it. Nor may an idle one
// be queried every second: each query restarts the driver's idle timer (20-28 s measured), so
// polling alone would keep it powered. After kIdleMs of idling the gate closes for kQuietMs, long
// enough for the GPU to suspend; if something else keeps it on, it is queried once and left alone
// again, up to kMaxQuietMs (longer, so that two dashboards out of step still leave a gap).
class GpuPollGate {
public:
    static constexpr uint64_t kIdleMs = 5000;
    static constexpr uint64_t kQuietMs = 40000;
    static constexpr uint64_t kMaxQuietMs = 80000;
    static constexpr double kIdleUtilPct = 5.0;  // waking the GPU to ask reads as a few percent

    // The GPU is suspended: when it wakes, query it at once.
    void onSuspended() { *this = GpuPollGate(); }

    bool mayQuery(uint64_t nowMs) const { return nowMs >= quietUntilMs_; }

    // A query was made and read utilPct (negative: it failed).
    void onQueried(double utilPct, uint64_t nowMs) {
        if (utilPct > kIdleUtilPct) {
            *this = GpuPollGate();
            return;
        }
        if (!idle_) {
            idle_ = true;
            idleSinceMs_ = nowMs;
        }
        if (nowMs - idleSinceMs_ < kIdleMs) return;
        quietUntilMs_ = nowMs + quietMs_;
        quietMs_ = std::min(quietMs_ * 2, kMaxQuietMs);
    }

private:
    bool idle_ = false;
    uint64_t idleSinceMs_ = 0;
    uint64_t quietUntilMs_ = 0;
    uint64_t quietMs_ = kQuietMs;
};

}  // namespace yad
