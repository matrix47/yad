#include "yad/detail_format.hpp"

#include <cmath>
#include <cstdio>

namespace yad {

namespace {

enum class Kind { None, PctTemp, Load, Mem, Swap, Disk, GpuMem, Power, Uptime, DriveTemp, Md };

struct Spec {
    Kind kind = Kind::None;
    std::string base;   // key up to and including the family, e.g. "matrix.mem.", "gpu.0."
    const char *value;  // PctTemp: "total" (cpu) or "util" (gpu)
};

bool endsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// "...gpu." or "...gpu.<digits>."
bool isGpuBase(std::string_view base) {
    if (endsWith(base, "gpu.") && (base.size() == 4 || base[base.size() - 5] == '.')) return true;
    if (base.size() < 2 || base.back() != '.') return false;
    size_t i = base.size() - 1;
    while (i > 0 && base[i - 1] >= '0' && base[i - 1] <= '9') --i;
    if (i == base.size() - 1) return false;
    return isGpuBase(base.substr(0, i));
}

// The family must be a whole key component: "mem." but not "xmem.".
bool familyIs(std::string_view base, std::string_view family) {
    return endsWith(base, family) && (base.size() == family.size() || base[base.size() - family.size() - 1] == '.');
}

Spec classify(std::string_view key) {
    Spec s;
    s.value = "";
    auto cut = [&](std::string_view suffix) { s.base.assign(key.substr(0, key.size() - suffix.size())); };
    if (endsWith(key, "sys.uptime") && (key.size() == 10 || key[key.size() - 11] == '.')) {
        cut("uptime");
        s.kind = Kind::Uptime;
    } else if (endsWith(key, "health.md") && (key.size() == 9 || key[key.size() - 10] == '.')) {
        cut("md");
        s.kind = Kind::Md;
    } else if (endsWith(key, "drives.temp_detail") && (key.size() == 18 || key[key.size() - 19] == '.')) {
        cut("temp_detail");
        s.kind = Kind::DriveTemp;
    } else if (endsWith(key, ".power_detail")) {
        cut("power_detail");
        if (isGpuBase(s.base)) s.kind = Kind::Power;
    } else if (endsWith(key, ".mem_detail")) {
        cut("mem_detail");
        if (isGpuBase(s.base)) s.kind = Kind::GpuMem;
    } else if (endsWith(key, ".detail")) {
        cut("detail");
        const std::string_view b = s.base;
        if (b.compare(0, 5, "disk.") == 0 || b.find(".disk.") != std::string_view::npos) {
            s.kind = Kind::Disk;
        } else if (familyIs(b, "cpu.")) {
            s.kind = Kind::PctTemp;
            s.value = "total";
        } else if (isGpuBase(b)) {
            s.kind = Kind::PctTemp;
            s.value = "util";
        } else if (familyIs(b, "load.")) {
            s.kind = Kind::Load;
        } else if (familyIs(b, "mem.")) {
            s.kind = Kind::Mem;
        } else if (familyIs(b, "swap.")) {
            s.kind = Kind::Swap;
        }
    }
    return s;
}

// "<pfx>load." -> "<pfx>cpu.freq_hz"
std::string loadFreqKey(const std::string &base) { return base.substr(0, base.size() - 5) + "cpu.freq_hz"; }

int roundInt(double v) { return static_cast<int>(std::llround(v)); }

}  // namespace

bool detailInputs(std::string_view key, std::vector<std::string> *inputs) {
    const Spec s = classify(key);
    if (s.kind == Kind::None) return false;
    if (!inputs) return true;
    auto add = [&](const char *name) { inputs->push_back(s.base + name); };
    switch (s.kind) {
        case Kind::PctTemp:
            add(s.value);
            add("temp");
            add("present");
            break;
        case Kind::Load:
            add("1m");
            inputs->push_back(loadFreqKey(s.base));
            break;
        case Kind::Mem:
        case Kind::Swap:
        case Kind::Disk:
            add("used_gb");
            add("total_gb");
            break;
        case Kind::GpuMem:
            add("mem_used_gb");
            add("mem_total_gb");
            add("present");
            break;
        case Kind::Power:
            add("power_w");
            add("power_limit_w");
            break;
        case Kind::Uptime: add("uptime_s"); break;
        case Kind::DriveTemp: add("temp_max"); break;
        case Kind::Md:
            add("md_active");
            add("md_required");
            break;
        case Kind::None: break;
    }
    return true;
}

bool formatDetail(const Snapshot &snap, std::string_view key, char *buf, size_t n) {
    if (n == 0) return false;
    buf[0] = '\0';
    const Spec s = classify(key);
    if (s.kind == Kind::None) return false;
    auto num = [&](const char *name, double &out) {
        bool ok = false;
        out = snap.getDouble(s.base + name, 0.0, &ok);
        return ok;
    };
    // A provider that knows there is no such device says so with "<base>present" = false.
    auto absent = [&]() { return snap.contains(s.base + "present") && !snap.getBool(s.base + "present", true); };

    switch (s.kind) {
        case Kind::PctTemp: {
            if (absent()) {
                std::snprintf(buf, n, "N/A");
                return true;
            }
            double v = 0.0, t = 0.0;
            const bool hasV = num(s.value, v), hasT = num("temp", t) && t >= 0.0;
            if (hasV && hasT) std::snprintf(buf, n, "%d%% %d°C", roundInt(v), roundInt(t));
            else if (hasV) std::snprintf(buf, n, "%d%%", roundInt(v));
            else if (hasT) std::snprintf(buf, n, "%d°C", roundInt(t));
            else return false;
            return true;
        }
        case Kind::Load: {
            double load = 0.0, hz = 0.0;
            if (!num("1m", load)) return false;
            bool ok = false;
            hz = snap.getDouble(loadFreqKey(s.base), 0.0, &ok);
            if (ok && hz >= 1e8) std::snprintf(buf, n, "%.2f %.1fG", load, hz / 1e9);
            else std::snprintf(buf, n, "%.2f", load);
            return true;
        }
        case Kind::Mem: {
            double used = 0.0, total = 0.0;
            if (!num("used_gb", used) || !num("total_gb", total) || total <= 0.0) return false;
            if (total < 2.0) std::snprintf(buf, n, "%.1f/%.1fG", used, total);
            else std::snprintf(buf, n, "%.1f/%.0fG", used, total);
            return true;
        }
        case Kind::Swap: {
            double used = 0.0, total = 0.0;
            if (!num("total_gb", total)) return false;
            if (total <= 0.0) {
                std::snprintf(buf, n, "0G");
                return true;
            }
            if (!num("used_gb", used)) return false;
            if (total < 1.0) std::snprintf(buf, n, "%.0f/%.0fM", used * 1024.0, total * 1024.0);
            else if (total < 2.0) std::snprintf(buf, n, "%.1f/%.1fG", used, total);
            else std::snprintf(buf, n, "%.1f/%.0fG", used, total);
            return true;
        }
        case Kind::Disk: {
            double used = 0.0, total = 0.0;
            if (!num("used_gb", used) || !num("total_gb", total) || total <= 0.0) return false;
            if (total >= 1000.0) std::snprintf(buf, n, "%.1f/%.1fT", used / 1024.0, total / 1024.0);
            else if (total >= 100.0) std::snprintf(buf, n, "%.0f/%.0fG", used, total);
            else if (total >= 10.0) std::snprintf(buf, n, "%.1f/%.0fG", used, total);
            else std::snprintf(buf, n, "%.1f/%.1fG", used, total);
            return true;
        }
        case Kind::GpuMem: {
            if (absent()) {
                std::snprintf(buf, n, "N/A");
                return true;
            }
            double used = 0.0, total = 0.0;
            if (!num("mem_used_gb", used) || !num("mem_total_gb", total) || total <= 0.0) return false;
            std::snprintf(buf, n, "%.1f/%.0fG", used, total);
            return true;
        }
        case Kind::Power: {
            double w = 0.0, limit = 0.0;
            if (!num("power_w", w)) return false;
            if (num("power_limit_w", limit) && limit > 0.0) std::snprintf(buf, n, "%.0f/%.0fW", w, limit);
            else std::snprintf(buf, n, "%.0fW", w);
            return true;
        }
        case Kind::Uptime: {
            double secs = 0.0;
            if (!num("uptime_s", secs)) return false;
            const long up = static_cast<long>(secs);
            if (up >= 86400) std::snprintf(buf, n, "%ldd%ldh", up / 86400, (up % 86400) / 3600);
            else if (up >= 3600) std::snprintf(buf, n, "%ldh%02ldm", up / 3600, (up % 3600) / 60);
            else std::snprintf(buf, n, "%ldm", up / 60);
            return true;
        }
        case Kind::DriveTemp: {
            double t = 0.0;
            if (!num("temp_max", t)) return false;
            std::snprintf(buf, n, "%.0f\xC2\xB0" "C", t);
            return true;
        }
        case Kind::Md: {  // md RAID members: active/required
            double active = 0.0, required = 0.0;
            if (!num("md_active", active) || !num("md_required", required)) return false;
            std::snprintf(buf, n, "%.0f/%.0f", active, required);
            return true;
        }
        case Kind::None: break;
    }
    return false;
}

}  // namespace yad
