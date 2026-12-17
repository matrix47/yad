#include "yad/providers.hpp"
#include "yad/ha_values.hpp"

#if __has_include(<cjson/cJSON.h>)
#include <cjson/cJSON.h>
#else
#include <cJSON.h>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace yad {

// <pfx><name>, in a stack buffer; nullptr view when it does not fit.
namespace {
class SuffixKey {
public:
    explicit SuffixKey(std::string_view pfx) : base_(pfx.size() <= sizeof(buf_) - 16 ? pfx.size() : 0), ok_(base_ == pfx.size()) {
        pfx.copy(buf_, base_);
    }
    std::string_view operator()(const char *name) {
        const size_t n = std::strlen(name);
        std::memcpy(buf_ + base_, name, n);
        return ok_ ? std::string_view(buf_, base_ + n) : std::string_view();
    }

private:
    char buf_[256];
    size_t base_;
    bool ok_;
};
}  // namespace

void writeDiskUsage(Snapshot &out, std::string_view pfx, double usedBytes, double totalBytes) {
    if (totalBytes <= 0.0 || pfx.empty()) return;  // empty: a name too long for a key
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    const double usedGb = std::max(0.0, usedBytes) / kGiB;
    const double totalGb = totalBytes / kGiB;
    SuffixKey key(pfx);
    out.set(key("used_pct"), std::clamp((100.0 * usedBytes) / totalBytes, 0.0, 100.0));
    out.set(key("used_gb"), usedGb);
    out.set(key("total_gb"), totalGb);
}

bool parseDiskSum(std::string_view spec, DiskSum &out) {
    out = DiskSum{};
    size_t pos = 0;
    while (pos <= spec.size()) {
        const size_t sep = spec.find_first_of("+,", pos);
        std::string_view item = spec.substr(pos, sep == std::string_view::npos ? std::string_view::npos : sep - pos);
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) item.remove_prefix(1);
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) item.remove_suffix(1);
        if (!item.empty()) {
            if (!out.name.empty()) out.name += '+';
            out.name.append(item.data(), item.size());
            out.items.emplace_back(item);
        }
        if (sep == std::string_view::npos) break;
        pos = sep + 1;
    }
    return out.items.size() >= 2;
}

bool DiskSumTotals::Names::add(std::string_view s) {
    for (int i = 0; i < n; ++i) {
        if (s == name[i]) return false;
    }
    if (n == kMax || s.size() >= sizeof(name[0])) return false;
    s.copy(name[n], s.size());
    name[n][s.size()] = '\0';
    ++n;
    return true;
}

void DiskSumTotals::addFs(std::string_view fsId, double usedBytes, double totalBytes) {
    if (totalBytes <= 0.0 || !fs_.add(fsId)) return;
    used_ += std::max(0.0, usedBytes);
    total_ += totalBytes;
}

void DiskSumTotals::addDisk(std::string_view disk, double rdBps, double wrBps, double maxBps) {
    if (!disks_.add(disk)) return;
    rd_ += rdBps;
    wr_ += wrBps;
    max_ = std::max(max_, maxBps);
}

void DiskSumTotals::write(Snapshot &out, std::string_view pfx) const {
    if (fs_.n > 0) writeDiskUsage(out, pfx, used_, total_);
    if (disks_.n > 0 && !pfx.empty()) {
        SuffixKey key(pfx);
        out.set(key("rd_bps"), rd_);
        out.set(key("wr_bps"), wr_);
        out.set(key("max_bps"), max_);
    }
}

std::string diskOfPartition(std::string_view dev) {
    // LVM / device-mapper volumes (vg1/volume_1, mapper/root) are whole volumes, not partitions.
    if (dev.find('/') != std::string_view::npos) return std::string(dev);
    size_t end = dev.size();
    while (end > 0 && std::isdigit(static_cast<unsigned char>(dev[end - 1]))) --end;
    if (end == dev.size() || end == 0) return std::string(dev);  // no partition number
    // nvme0n1p3 / mmcblk0p1 / loop0p1: the disk name itself ends in a digit, partitions add "pN"
    if (dev[end - 1] == 'p' && end >= 2 && std::isdigit(static_cast<unsigned char>(dev[end - 2]))) {
        return std::string(dev.substr(0, end - 1));
    }
    // nvme0n1, mmcblk0, md127, dm-0 ... are whole devices already; sdb1 / vda2 / hdc1 are partitions
    for (std::string_view whole : {"nvme", "mmcblk", "loop", "md", "dm-", "nbd", "zram", "sr"}) {
        if (dev.substr(0, whole.size()) == whole) return std::string(dev);
    }
    return std::string(dev.substr(0, end));
}

double diskMaxBpsHint(std::string_view dev, bool rotational) {
    if (rotational) return 300e6;
    if (dev.substr(0, 4) == "nvme") return 4000e6;
    return 600e6;
}

static bool extractLabel(std::string_view labels, std::string_view key, std::string_view &outVal) {
    size_t searchFrom = 0;
    while (searchFrom < labels.size()) {
        const size_t pos = labels.find(key, searchFrom);
        if (pos == std::string_view::npos) return false;
        const size_t afterKey = pos + key.size();
        if ((pos == 0 || labels[pos - 1] == ',' || labels[pos - 1] == ' ' || labels[pos - 1] == '{') &&
            afterKey + 1 < labels.size() && labels[afterKey] == '=' && labels[afterKey + 1] == '"') {
            const size_t valStart = afterKey + 2;
            const size_t valEnd = labels.find('"', valStart);
            if (valEnd == std::string_view::npos) return false;
            outVal = labels.substr(valStart, valEnd - valStart);
            return true;
        }
        searchFrom = afterKey;
    }
    return false;
}

static bool parsePromLine(std::string_view line,
                          std::string_view &outName,
                          std::string_view &outLabels,
                          double &outVal) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size() || line[i] == '#') return false;

    const size_t nameStart = i;
    // Quick prefix reject: we only consume node_* / nvidia_* / DCGM_* metrics
    const char c0 = line[nameStart];
    if (c0 != 'n' && c0 != 'D') return false;

    while (i < line.size() && line[i] != '{' && line[i] != ' ' && line[i] != '\t') ++i;
    outName = line.substr(nameStart, i - nameStart);
    if (outName.empty()) return false;

    outLabels = {};
    if (i < line.size() && line[i] == '{') {
        const size_t lStart = i + 1;
        size_t lEnd = lStart;
        bool inQuote = false;
        while (lEnd < line.size()) {
            if (line[lEnd] == '"' && (lEnd == lStart || line[lEnd - 1] != '\\')) {
                inQuote = !inQuote;
            } else if (line[lEnd] == '}' && !inQuote) {
                break;
            }
            ++lEnd;
        }
        if (lEnd >= line.size()) return false;
        outLabels = line.substr(lStart, lEnd - lStart);
        i = lEnd + 1;
    }

    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size()) return false;

    // Copy numeric tail into stack buffer so strtod has guaranteed NUL terminator without heap alloc
    char numBuf[64];
    const size_t rem = std::min(line.size() - i, sizeof(numBuf) - 1);
    std::memcpy(numBuf, line.data() + i, rem);
    numBuf[rem] = '\0';
    char *end = nullptr;
    outVal = std::strtod(numBuf, &end);
    return end != numBuf && std::isfinite(outVal);
}

void NodeExporterParser::beginPoll() {
    lineBuf_.clear();
    curSlowestSec_ = -1.0;
    curSlowestName_.clear();
    cpuTotalSum_ = 0.0;
    cpuIdleSum_ = 0.0;
    cpuIdleCount_ = 0;
    sawCpu_ = false;
    load1_ = 0.0;
    sawLoad_ = false;
    maxCpuFreqHz_ = -1.0;
    memTotalBytes_ = 0.0;
    memAvailBytes_ = -1.0;
    memFreeCacheBytes_ = 0.0;
    swapTotalBytes_ = 0.0;
    swapFreeBytes_ = 0.0;
    sawMem_ = false;
    fsRootSizeBytes_ = 0.0;
    fsRootAvailBytes_ = 0.0;
    sawFsRootSize_ = false;
    sawFsRootAvail_ = false;
    curFs_.clear();
    rootDev_.clear();
    diskSerial_.clear();
    diskRotational_.clear();
    curMount_.clear();
    diskSpunDown_.clear();
    curDiskIo_.clear();
    cpuTempC_ = -1.0;
    thermalZoneCpuTempC_ = -1.0;
    cpuTempPriority_ = 99;
    hwmonChipNames_.clear();
    hwmonLabels_.clear();
    hwmonTemps_.clear();
    sawVoltAlarm_ = false;
    voltAlarm_ = false;
    sawBtrfs_ = false;
    btrfsErrors_ = 0.0;
    sawSystemdFailed_ = false;
    systemdFailed_ = 0.0;
    sawMd_ = false;
    mdDegraded_ = mdFailed_ = mdActive_ = mdRequired_ = 0.0;
    bootTimeSec_ = -1.0;
    scrapeTimeSec_ = -1.0;
    driveTempMaxC_ = -1.0;
    curNet_.clear();
    gpuUtilPct_ = -1.0;
    gpuTempC_ = -1.0;
    gpuMemUsedBytes_ = -1.0;
    gpuMemTotalBytes_ = -1.0;
    gpuMemFreeBytes_ = -1.0;
    curGpus_.clear();
}

void NodeExporterParser::feed(const char *data, size_t len) {
    if (!data || len == 0) return;
    std::string_view sv(data, len);

    // If a partial line was carried over from the previous TCP chunk, complete it first.
    if (!lineBuf_.empty()) {
        const size_t nl = sv.find('\n');
        if (nl == std::string_view::npos) {
            lineBuf_.append(data, len);
            return;
        }
        lineBuf_.append(data, nl);
        std::string_view completed(lineBuf_);
        if (!completed.empty() && completed.back() == '\r') completed.remove_suffix(1);
        processLine(completed);
        lineBuf_.clear();
        sv.remove_prefix(nl + 1);
    }

    // Zero-copy scan over complete lines directly inside `sv`!
    while (!sv.empty()) {
        const size_t nl = sv.find('\n');
        if (nl == std::string_view::npos) {
            lineBuf_.assign(sv.data(), sv.size());
            break;
        }
        std::string_view line = sv.substr(0, nl);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        processLine(line);
        sv.remove_prefix(nl + 1);
    }
}

void NodeExporterParser::processLine(std::string_view line) {
    std::string_view name;
    std::string_view labels;
    double val = 0.0;
    if (!parsePromLine(line, name, labels, val)) return;

    if (name == "node_scrape_collector_duration_seconds") {
        if (val > curSlowestSec_) {
            curSlowestSec_ = val;
            std::string_view c;
            if (extractLabel(labels, "collector", c)) curSlowestName_.assign(c.data(), c.size());
        }
        return;
    }

    if (name == "node_cpu_seconds_total") {
        sawCpu_ = true;
        cpuTotalSum_ += val;
        std::string_view mode;
        if (extractLabel(labels, "mode", mode)) {
            if (mode == "idle") ++cpuIdleCount_;
            if (mode == "idle" || mode == "iowait") {
                cpuIdleSum_ += val;
            }
        }
        return;
    }
    if (name == "node_load1") { sawLoad_ = true; load1_ = val; return; }
    if (name == "node_cpu_scaling_frequency_hertz") {
        if (val > maxCpuFreqHz_) maxCpuFreqHz_ = val;
        return;
    }
    if (name == "node_memory_MemTotal_bytes") { sawMem_ = true; memTotalBytes_ = val; return; }
    if (name == "node_memory_MemAvailable_bytes") { sawMem_ = true; memAvailBytes_ = val; return; }
    if (name == "node_memory_MemFree_bytes" || name == "node_memory_Buffers_bytes" ||
        name == "node_memory_Cached_bytes") {
        memFreeCacheBytes_ += val;
        return;
    }
    if (name == "node_memory_SwapTotal_bytes") { sawMem_ = true; swapTotalBytes_ = val; return; }
    if (name == "node_memory_SwapFree_bytes") { sawMem_ = true; swapFreeBytes_ = val; return; }

    if (name == "node_disk_info") {
        std::string_view dev, serial, rot;
        if (!extractLabel(labels, "device", dev)) return;
        if (extractLabel(labels, "serial", serial) && !serial.empty()) {
            diskSerial_[std::string(dev)] = std::string(serial);
        }
        if (extractLabel(labels, "rotational", rot)) diskRotational_[std::string(dev)] = (rot == "1");
        return;
    }

    // Textfile metric (e.g. Synology DSM syno_spindown): 1 while the drive is spun down.
    if (name == "node_disk_spun_down") {
        std::string_view dev, serial;
        if (!extractLabel(labels, "device", dev)) return;
        diskSpunDown_[std::string(dev)] = val > 0.5;
        if (extractLabel(labels, "serial", serial) && !serial.empty()) {
            diskSerial_.try_emplace(std::string(dev), std::string(serial));
        }
        return;
    }

    if (name == "node_disk_read_bytes_total" || name == "node_disk_written_bytes_total") {
        std::string_view dev;
        if (!extractLabel(labels, "device", dev)) return;
        auto &io = curDiskIo_[std::string(dev)];
        if (name == "node_disk_read_bytes_total") io.rdBytes = val;
        else io.wrBytes = val;
        return;
    }

    if (name == "node_filesystem_size_bytes" || name == "node_filesystem_avail_bytes" ||
        name == "node_filesystem_free_bytes") {
        std::string_view dev;
        // Per-partition sizes; btrfs subvolumes repeat the same device, which just overwrites.
        if (extractLabel(labels, "device", dev) && dev.substr(0, 5) == "/dev/") {
            auto &fs = curFs_[std::string(dev.substr(5))];
            if (name == "node_filesystem_size_bytes") fs.sizeBytes = val;
            else if (name == "node_filesystem_free_bytes") fs.freeBytes = val;
        }
        if (name == "node_filesystem_free_bytes") return;
        std::string_view mp, fstype;
        if (extractLabel(labels, "mountpoint", mp) && !mp.empty() && mp != "/") {
            // Other mountpoints by path: disk./volume1.* (same naming as the local source).
            auto &m = curMount_[std::string(mp)];
            if (name == "node_filesystem_size_bytes") m.sizeBytes = val;
            else m.freeBytes = val;
            if (m.dev.empty() && dev.substr(0, 5) == "/dev/") m.dev.assign(dev.substr(5));
        }
        if (mp == "/") {
            extractLabel(labels, "fstype", fstype);
            if (fstype != "rootfs" && fstype != "tmpfs") {
                if (rootDev_.empty() && dev.substr(0, 5) == "/dev/") rootDev_.assign(dev.substr(5));
                if (name == "node_filesystem_size_bytes" && val > 0.0) {
                    fsRootSizeBytes_ = val;
                    sawFsRootSize_ = true;
                } else if (name == "node_filesystem_avail_bytes") {
                    fsRootAvailBytes_ = val;
                    sawFsRootAvail_ = true;
                }
            }
        }
        return;
    }

    if (name == "node_hwmon_chip_names") {
        std::string_view chip, chipName;
        if (extractLabel(labels, "chip", chip) && extractLabel(labels, "chip_name", chipName)) {
            hwmonChipNames_[std::string(chip)] = std::string(chipName);
        }
        return;
    }

    if (name == "node_hwmon_sensor_label") {
        std::string_view chip, sensor, lbl;
        if (extractLabel(labels, "chip", chip) && extractLabel(labels, "sensor", sensor) &&
            extractLabel(labels, "label", lbl)) {
            std::string key(chip);
            key += '/';
            key.append(sensor.data(), sensor.size());
            hwmonLabels_[key] = std::string(lbl);
        }
        return;
    }

    if (name == "node_hwmon_temp_celsius") {
        std::string_view chip, sensor;
        extractLabel(labels, "chip", chip);
        extractLabel(labels, "sensor", sensor);
        hwmonTemps_.push_back({std::string(chip), std::string(sensor), val});
        return;
    }

    if (name == "node_thermal_zone_temp") {
        std::string_view type;
        if (extractLabel(labels, "type", type) &&
            (type.find("cpu") != std::string_view::npos ||
             type.find("pkg") != std::string_view::npos ||
             type.find("soc") != std::string_view::npos)) {
            if (thermalZoneCpuTempC_ < 0.0) thermalZoneCpuTempC_ = val;
        }
        return;
    }

    if (name == "node_hwmon_in_lcrit_alarm_volts") {
        sawVoltAlarm_ = true;
        if (val > 0.5) voltAlarm_ = true;
        return;
    }

    if (name == "node_btrfs_device_errors_total") {
        sawBtrfs_ = true;
        btrfsErrors_ += val;
        return;
    }

    if (name == "node_systemd_units") {
        std::string_view state;
        if (extractLabel(labels, "state", state) && state == "failed") {
            sawSystemdFailed_ = true;
            systemdFailed_ = val;
        }
        return;
    }

    if (name == "node_md_degraded") { sawMd_ = true; mdDegraded_ += val; return; }
    if (name == "node_md_disks_required") { sawMd_ = true; mdRequired_ += val; return; }
    if (name == "node_md_disks") {
        std::string_view state;
        if (extractLabel(labels, "state", state)) {
            sawMd_ = true;
            if (state == "active") mdActive_ += val;
            else if (state == "failed") mdFailed_ += val;
        }
        return;
    }
    if (name == "node_boot_time_seconds") { bootTimeSec_ = val; return; }
    if (name == "node_time_seconds") { scrapeTimeSec_ = val; return; }

    if (name == "node_network_up" || name == "node_network_receive_bytes_total" ||
        name == "node_network_transmit_bytes_total") {
        std::string_view dev;
        if (!extractLabel(labels, "device", dev) || dev.empty() || dev == "lo") return;
        auto &ns = curNet_[std::string(dev)];
        if (name == "node_network_up") { ns.up = (val > 0.5); ns.hasUp = true; }
        else if (name == "node_network_receive_bytes_total") { ns.rxBytes = val; ns.hasRx = true; }
        else { ns.txBytes = val; ns.hasTx = true; }
        return;
    }

    // IP-level byte counters (netstat collector) as the pseudo interface "ip": a fallback for NICs
    // whose own byte counters are broken (e.g. Synology DSM eth0 tx_bytes).
    if (name == "node_netstat_IpExt_InOctets" || name == "node_netstat_IpExt_OutOctets") {
        auto &ns = curNet_["ip"];
        if (name == "node_netstat_IpExt_InOctets") { ns.rxBytes = val; ns.hasRx = true; }
        else { ns.txBytes = val; ns.hasTx = true; }
        return;
    }

    if (name.size() > 9 && name.substr(0, 9) == "node_gpu_") {
        std::string_view gpuIdx = "0";
        extractLabel(labels, "gpu", gpuIdx);
        auto &g = curGpus_[std::string(gpuIdx)];
        if (name == "node_gpu_suspended") {
            g.suspended = (val > 0.5) ? 1 : 0;
        } else if (name == "node_gpu_utilization_ratio") {
            g.utilPct = val * 100.0;
        } else if (name == "node_gpu_memory_used_bytes") {
            g.memUsedBytes = val;
        } else if (name == "node_gpu_memory_total_bytes") {
            g.memTotalBytes = val;
        } else if (name == "node_gpu_temperature_celsius") {
            g.tempC = val;
        } else if (name == "node_gpu_power_watts") {
            g.powerW = val;
        } else if (name == "node_gpu_power_limit_watts") {
            g.powerLimitW = val;
        } else if (name == "node_gpu_memory_utilization_ratio") {
            g.memUtilPct = val * 100.0;
        } else if (name == "node_gpu_encoder_utilization_ratio") {
            g.encPct = val * 100.0;
        } else if (name == "node_gpu_decoder_utilization_ratio") {
            g.decPct = val * 100.0;
        } else if (name == "node_gpu_fan_speed_ratio") {
            g.fanPct = val * 100.0;
        }
        return;
    }

    if (name == "nvidia_smi_utilization_gpu_ratio") gpuUtilPct_ = val * 100.0;
    else if (name == "nvidia_gpu_duty_cycle" || name == "DCGM_FI_DEV_GPU_UTIL") gpuUtilPct_ = val;
    else if (name == "nvidia_smi_temperature_gpu" || name == "nvidia_gpu_temperature_celsius" ||
             name == "DCGM_FI_DEV_GPU_TEMP") gpuTempC_ = val;
    else if (name == "nvidia_smi_memory_used_bytes" || name == "nvidia_gpu_memory_used_bytes") gpuMemUsedBytes_ = val;
    else if (name == "nvidia_smi_memory_total_bytes" || name == "nvidia_gpu_memory_total_bytes") gpuMemTotalBytes_ = val;
    else if (name == "DCGM_FI_DEV_FB_USED") gpuMemUsedBytes_ = val * 1024.0 * 1024.0;
    else if (name == "DCGM_FI_DEV_FB_FREE") gpuMemFreeBytes_ = val * 1024.0 * 1024.0;
}

// Byte counter delta per second. Old and 32-bit kernels keep 32-bit counters that wrap at 2^32;
// a drop that only makes sense as such a wrap counts as one, any other drop as a reset (0).
static double counterRate(double cur, double prev, double dtSec) {
    if (cur >= prev) return (cur - prev) / dtSec;
    constexpr double k32 = 4294967296.0;
    if (prev < k32 && cur + k32 - prev < k32 / 2) return (cur + k32 - prev) / dtSec;
    return 0.0;
}

static bool isVirtualNetDevice(const std::string &d) {
    if (d == "ip") return true;  // IP-level pseudo interface, not a NIC
    static const char *const kPrefixes[] = {"lo", "docker", "veth", "br-", "virbr", "wg", "tun", "tap",
                                            "vmnet", "vboxnet", "zt", "tailscale", "cni", "flannel",
                                            "cali", "dummy", "ifb", "sit", "ip6tnl", "gre", "podman", "lxc"};
    for (const char *p : kPrefixes) {
        if (d.rfind(p, 0) == 0) return true;
    }
    return false;
}

void NodeExporterParser::writeMetrics(const std::string &pfx, double cpuPct, double dtSec, Snapshot &out) const {
    out.set(pfx + "_seq", static_cast<double>(pollSeq_));
    if (sawCpu_) {
        out.set(pfx + "cpu.total", cpuPct);
        if (cpuTempC_ >= 0.0) out.set(pfx + "cpu.temp", cpuTempC_);
    }

    if (sawLoad_) {
        const int nCpu = std::max(1, cpuIdleCount_);
        const double load1 = std::max(0.0, load1_ - loadBaseline_);
        const double loadPct = std::clamp((100.0 * load1) / static_cast<double>(nCpu), 0.0, 100.0);
        out.set(pfx + "load.1m", load1);
        out.set(pfx + "load.pct", loadPct);
        const double freqHz = (maxCpuFreqHz_ >= 1e8) ? maxCpuFreqHz_ : fallbackCpuFreqHz_;
        if (freqHz >= 1e8) out.set(pfx + "cpu.freq_hz", freqHz);
    }

    if (sawMem_ && memTotalBytes_ > 0.0) {
        const double availBytes = memAvailBytes_ >= 0.0 ? memAvailBytes_ : memFreeCacheBytes_;
        const double usedBytes = std::max(0.0, memTotalBytes_ - availBytes);
        const double pct = (100.0 * usedBytes) / memTotalBytes_;
        const double usedGb = usedBytes / (1024.0 * 1024.0 * 1024.0);
        const double totalGb = memTotalBytes_ / (1024.0 * 1024.0 * 1024.0);
        out.set(pfx + "mem.used_pct", pct);
        out.set(pfx + "mem.used_gb", usedGb);
        out.set(pfx + "mem.total_gb", totalGb);

        if (swapTotalBytes_ > 0.0) {
            const double swapUsed = std::max(0.0, swapTotalBytes_ - swapFreeBytes_);
            const double swapPct = (100.0 * swapUsed) / swapTotalBytes_;
            const double sUsedGb = swapUsed / (1024.0 * 1024.0 * 1024.0);
            const double sTotalGb = swapTotalBytes_ / (1024.0 * 1024.0 * 1024.0);
            out.set(pfx + "swap.used_pct", swapPct);
            out.set(pfx + "swap.used_gb", sUsedGb);
            out.set(pfx + "swap.total_gb", sTotalGb);
        } else {
            out.set(pfx + "swap.used_pct", 0.0);
            out.set(pfx + "swap.total_gb", 0.0);  // the detail line shows "0G"
        }
    }

    if (sawFsRootSize_ && sawFsRootAvail_ && fsRootSizeBytes_ > 0.0) {
        writeDiskUsage(out, pfx + "disk.", fsRootSizeBytes_ - fsRootAvailBytes_, fsRootSizeBytes_);
    }

    // Per whole disk, all mounted partitions summed: disk.<kernel name>.* and, when the
    // exporter has node_disk_info, the stable disk.<serial>.* (udev ID_SERIAL_SHORT).
    {
        std::unordered_map<std::string, std::pair<double, double>> disks;  // used, total
        for (const auto &[part, fs] : curFs_) {
            if (fs.sizeBytes <= 0.0 || fs.freeBytes < 0.0) continue;
            auto &d = disks[diskOfPartition(part)];
            d.first += fs.sizeBytes - fs.freeBytes;
            d.second += fs.sizeBytes;
        }
        for (const auto &[disk, ut] : disks) {
            writeDiskUsage(out, pfx + "disk." + disk + ".", ut.first, ut.second);
            auto it = diskSerial_.find(disk);
            if (it != diskSerial_.end()) writeDiskUsage(out, pfx + "disk." + it->second + ".", ut.first, ut.second);
        }
    }

    for (const auto &[mp, fs] : curMount_) {
        if (fs.sizeBytes > 0.0 && fs.freeBytes >= 0.0) {
            writeDiskUsage(out, pfx + "disk." + mp + ".", fs.sizeBytes - fs.freeBytes, fs.sizeBytes);
        }
    }

    // Drive power state: disk.<kernel name|serial>.spinning
    for (const auto &[disk, down] : diskSpunDown_) {
        out.set(pfx + "disk." + disk + ".spinning", !down);
        auto ser = diskSerial_.find(disk);
        if (ser != diskSerial_.end()) out.set(pfx + "disk." + ser->second + ".spinning", !down);
    }

    // Per-disk throughput: disk.<kernel name|serial>.{rd_bps,wr_bps,max_bps}
    struct IoRates { double rd = 0.0, wr = 0.0, max = 0.0; };
    std::unordered_map<std::string, IoRates> ioRates;  // only for disk sums
    for (const auto &[disk, io] : curDiskIo_) {
        double rd = 0.0, wr = 0.0;
        auto prev = prevDiskIo_.find(disk);
        if (prev != prevDiskIo_.end()) {
            if (io.rdBytes >= 0.0 && prev->second.rdBytes >= 0.0 && io.rdBytes >= prev->second.rdBytes)
                rd = (io.rdBytes - prev->second.rdBytes) / dtSec;
            if (io.wrBytes >= 0.0 && prev->second.wrBytes >= 0.0 && io.wrBytes >= prev->second.wrBytes)
                wr = (io.wrBytes - prev->second.wrBytes) / dtSec;
        }
        auto rot = diskRotational_.find(disk);
        const double maxBps = diskMaxBpsHint(disk, rot != diskRotational_.end() && rot->second);
        auto ser = diskSerial_.find(disk);
        for (const std::string *name : {&disk, ser != diskSerial_.end() ? &ser->second : nullptr}) {
            if (!name) continue;
            const std::string dp = pfx + "disk." + *name + ".";
            out.set(dp + "rd_bps", rd);
            out.set(dp + "wr_bps", wr);
            out.set(dp + "max_bps", maxBps);
        }
        if (!diskSums_.empty()) ioRates[disk] = {rd, wr, maxBps};
    }

    // Disk sums ("/+/volume1"): each filesystem and each disk once, however many items name it.
    for (const DiskSum &sum : diskSums_) {
        DiskSumTotals t;
        auto addDiskIo = [&](const std::string &disk) {
            auto it = ioRates.find(disk);
            if (it != ioRates.end()) t.addDisk(disk, it->second.rd, it->second.wr, it->second.max);
        };
        for (const std::string &item : sum.items) {
            if (item == "/" && !rootDev_.empty()) {
                if (sawFsRootSize_ && sawFsRootAvail_) t.addFs(rootDev_, fsRootSizeBytes_ - fsRootAvailBytes_, fsRootSizeBytes_);
                addDiskIo(diskOfPartition(rootDev_));
            } else if (!item.empty() && item[0] == '/') {
                auto m = curMount_.find(item);
                if (m == curMount_.end() || m->second.dev.empty()) continue;
                if (m->second.sizeBytes > 0.0 && m->second.freeBytes >= 0.0) {
                    t.addFs(m->second.dev, m->second.sizeBytes - m->second.freeBytes, m->second.sizeBytes);
                }
                addDiskIo(diskOfPartition(m->second.dev));
            } else {
                std::string disk = item;  // kernel name, or a serial
                for (const auto &[d, serial] : diskSerial_) {
                    if (serial == item) disk = d;
                }
                for (const auto &[part, fs] : curFs_) {
                    if (fs.sizeBytes > 0.0 && fs.freeBytes >= 0.0 && diskOfPartition(part) == disk) {
                        t.addFs(part, fs.sizeBytes - fs.freeBytes, fs.sizeBytes);
                    }
                }
                addDiskIo(disk);
            }
        }
        t.write(out, pfx + "disk." + sum.name + ".");
    }

    if (sawVoltAlarm_) {
        out.set(pfx + "health.volt_ok", !voltAlarm_);
    }
    if (sawBtrfs_) {
        out.set(pfx + "health.btrfs_ok", btrfsErrors_ < 0.5);
    }
    if (sawSystemdFailed_) {
        out.set(pfx + "health.systemd_ok", systemdFailed_ < 0.5);
    }
    if (sawMd_) {
        // OK = no array degraded and no failed member; the health.md detail line shows "5/5".
        out.set(pfx + "health.md_ok", mdDegraded_ < 0.5 && mdFailed_ < 0.5);
        out.set(pfx + "health.md_active", mdActive_);
        out.set(pfx + "health.md_required", mdRequired_);
    }
    if (bootTimeSec_ > 0.0 && scrapeTimeSec_ > bootTimeSec_) {
        const long up = static_cast<long>(scrapeTimeSec_ - bootTimeSec_);
        out.set(pfx + "sys.uptime_s", static_cast<double>(up));  // the "sys.uptime" detail line
    }
    if (driveTempMaxC_ >= 0.0) out.set(pfx + "drives.temp_max", driveTempMaxC_);

    double allNetRxBps = 0.0, allNetTxBps = 0.0;
    bool allNetUp = false, sawPhysNet = false;
    for (const auto &[dev, ns] : curNet_) {
        const std::string np = pfx + "net." + dev + ".";
        const bool isUp = ns.hasUp ? ns.up : true;
        out.set(np + "up", isUp);
        double rxBps = 0.0, txBps = 0.0;
        auto it = prevNet_.find(dev);
        if (it != prevNet_.end() && it->second.valid) {
            if (ns.hasRx) rxBps = counterRate(ns.rxBytes, it->second.rxBytes, dtSec);
            if (ns.hasTx) txBps = counterRate(ns.txBytes, it->second.txBytes, dtSec);
        }
        out.set(np + "rx_bps", rxBps);
        out.set(np + "tx_bps", txBps);
        if (!isVirtualNetDevice(dev)) {
            sawPhysNet = true;
            allNetUp = allNetUp || isUp;
            allNetRxBps += rxBps;
            allNetTxBps += txBps;
        }
        if (dev == autoNetDev_) {
            // "auto" alias: the host's main physical interface, for cards that don't know its name.
            const std::string ap = pfx + "net.auto.";
            out.set(ap + "up", isUp);
            out.set(ap + "rx_bps", rxBps);
            out.set(ap + "tx_bps", txBps);
        }
    }
    if (sawPhysNet) {
        const std::string ap = pfx + "net.all.";
        out.set(ap + "up", allNetUp);
        out.set(ap + "rx_bps", allNetRxBps);
        out.set(ap + "tx_bps", allNetTxBps);
    }

    if (!curGpus_.empty()) {
        for (const auto &[idx, g] : curGpus_) {
            const std::string gp = pfx + "gpu." + idx + ".";
            double memPct = -1.0;
            out.set(gp + "suspended", g.suspended != 0);
            if (g.utilPct >= 0.0) {
                out.set(gp + "util", g.utilPct);
                if (g.tempC >= 0.0) out.set(gp + "temp", g.tempC);
            }
            if (g.memUsedBytes >= 0.0 && g.memTotalBytes > 0.0) {
                const double pct = (100.0 * g.memUsedBytes) / g.memTotalBytes;
                const double usedGb = g.memUsedBytes / (1024.0 * 1024.0 * 1024.0);
                const double totalGb = g.memTotalBytes / (1024.0 * 1024.0 * 1024.0);
                memPct = pct;
                out.set(gp + "mem_pct", pct);
                out.set(gp + "mem_used_gb", usedGb);
                out.set(gp + "mem_total_gb", totalGb);
            }
            if (g.powerW >= 0.0) {
                out.set(gp + "power_w", g.powerW);
                if (g.powerLimitW > 0.0) {
                    out.set(gp + "power_limit_w", g.powerLimitW);
                    out.set(gp + "power_pct", (100.0 * g.powerW) / g.powerLimitW);
                }
            }
            if (g.memUtilPct >= 0.0) out.set(gp + "mem_util", g.memUtilPct);
            if (g.encPct >= 0.0) out.set(gp + "enc_pct", g.encPct);
            if (g.decPct >= 0.0) out.set(gp + "dec_pct", g.decPct);
            if (g.fanPct >= 0.0) out.set(gp + "fan_pct", g.fanPct);

            if (idx == "0") {
                if (g.utilPct >= 0.0) out.set(pfx + "gpu.util", g.utilPct);
                if (g.tempC >= 0.0) out.set(pfx + "gpu.temp", g.tempC);
                if (g.memUsedBytes >= 0.0 && g.memTotalBytes > 0.0) {
                    out.set(pfx + "gpu.mem_pct", memPct);
                    out.set(pfx + "gpu.mem_used_gb", g.memUsedBytes / (1024.0 * 1024.0 * 1024.0));
                    out.set(pfx + "gpu.mem_total_gb", g.memTotalBytes / (1024.0 * 1024.0 * 1024.0));
                }
                if (g.powerW >= 0.0) {
                    out.set(pfx + "gpu.power_w", g.powerW);
                    if (g.powerLimitW > 0.0) out.set(pfx + "gpu.power_limit_w", g.powerLimitW);
                }
            }
        }
    } else {
        if (gpuUtilPct_ >= 0.0) out.set(pfx + "gpu.util", gpuUtilPct_);
        if (gpuTempC_ >= 0.0) out.set(pfx + "gpu.temp", gpuTempC_);

        if (gpuMemUsedBytes_ >= 0.0 && (gpuMemTotalBytes_ > 0.0 || gpuMemFreeBytes_ >= 0.0)) {
            const double total = (gpuMemTotalBytes_ > 0.0) ? gpuMemTotalBytes_ : (gpuMemUsedBytes_ + gpuMemFreeBytes_);
            if (total > 0.0) {
                const double pct = (100.0 * gpuMemUsedBytes_) / total;
                const double usedGb = gpuMemUsedBytes_ / (1024.0 * 1024.0 * 1024.0);
                const double totalGb = total / (1024.0 * 1024.0 * 1024.0);
                out.set(pfx + "gpu.mem_pct", pct);
                out.set(pfx + "gpu.mem_used_gb", usedGb);
                out.set(pfx + "gpu.mem_total_gb", totalGb);
            }
        }
    }
}

void NodeExporterParser::pickAutoNetDevice() {
    // Keep the current choice while it exists and is up, so the card doesn't hop between NICs.
    auto cur = curNet_.find(autoNetDev_);
    if (cur != curNet_.end() && (!cur->second.hasUp || cur->second.up)) return;
    std::string best;
    double bestBytes = -1.0;
    bool bestUp = false;
    for (const auto &[dev, ns] : curNet_) {
        if (isVirtualNetDevice(dev)) continue;
        const bool up = !ns.hasUp || ns.up;
        const double bytes = ns.rxBytes + ns.txBytes;
        if ((up && !bestUp) || (up == bestUp && bytes > bestBytes)) {
            best = dev;
            bestBytes = bytes;
            bestUp = up;
        }
    }
    if (!best.empty()) autoNetDev_ = best;
}

void NodeExporterParser::endPoll(double nowSec, Snapshot &out, bool alsoWriteUnprefixed) {
    if (!lineBuf_.empty()) {
        if (lineBuf_.back() == '\r') lineBuf_.pop_back();
        processLine(lineBuf_);
        lineBuf_.clear();
    }
    lastSlowestMs_ = (curSlowestSec_ >= 0.0) ? curSlowestSec_ * 1000.0 : -1.0;
    lastSlowestName_ = curSlowestName_;

    const double dtSec = (prevTimeSec_ > 0.0 && nowSec > prevTimeSec_)
                             ? std::max(0.05, nowSec - prevTimeSec_)
                             : 1.0;
    prevTimeSec_ = nowSec;

    double cpuPct = 0.0;
    if (sawCpu_) {
        if (hasPrevCpu_ && cpuTotalSum_ > prevCpuTotal_) {
            const double dTotal = cpuTotalSum_ - prevCpuTotal_;
            const double dIdle = std::max(0.0, cpuIdleSum_ - prevCpuIdle_);
            const double dActive = std::max(0.0, dTotal - dIdle);
            cpuPct = std::clamp((100.0 * dActive) / dTotal, 0.0, 100.0);
        }
        prevCpuTotal_ = cpuTotalSum_;
        prevCpuIdle_ = cpuIdleSum_;
        hasPrevCpu_ = true;
    }

    for (const auto &ht : hwmonTemps_) {
        auto it = hwmonChipNames_.find(ht.chip);
        const std::string &resolved = (it != hwmonChipNames_.end()) ? it->second : ht.chip;
        int prio = 99;
        if (resolved.find("coretemp") != std::string::npos) prio = 0;
        else if (resolved.find("k10temp") != std::string::npos) prio = 1;
        else if (resolved.find("zenpower") != std::string::npos) prio = 2;
        else if (resolved.find("cpu_thermal") != std::string::npos || resolved.find("rp1_adc") != std::string::npos) prio = 2;
        else if (resolved.find("acpitz") != std::string::npos) prio = 3;
        if (prio == 99) {
            // Unknown chip (e.g. a vendor board driver like zyxel_sensors): trust a sensor labelled as the CPU.
            auto lit = hwmonLabels_.find(ht.chip + "/" + ht.sensor);
            if (lit != hwmonLabels_.end()) {
                std::string l = lit->second;
                for (char &ch : l) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (l == "cpu" || l.rfind("cpu ", 0) == 0 || l.rfind("package id", 0) == 0 ||
                    l == "tctl" || l == "tdie" || l == "soc") {
                    prio = 4;
                }
            }
        }
        if (prio < 99 && (prio < cpuTempPriority_ ||
                          (prio == cpuTempPriority_ && (cpuTempC_ < 0.0 || ht.sensor == "temp0" || ht.sensor == "temp1")))) {
            if (prio < cpuTempPriority_ || cpuTempC_ < 0.0 || ht.sensor == "temp0") {
                cpuTempPriority_ = prio;
                cpuTempC_ = ht.val;
            }
        }
        if (resolved == "drivetemp" && ht.val > driveTempMaxC_) driveTempMaxC_ = ht.val;
        if (gpuTempC_ < 0.0 && resolved.find("amdgpu") != std::string::npos && ht.sensor == "temp1") {
            gpuTempC_ = ht.val;
        }
    }
    if (cpuTempC_ < 0.0 && thermalZoneCpuTempC_ >= 0.0) {
        cpuTempC_ = thermalZoneCpuTempC_;
    }

    pickAutoNetDevice();
    ++pollSeq_;
    writeMetrics(prefix_, cpuPct, dtSec, out);
    if (alsoWriteUnprefixed && !prefix_.empty()) {
        writeMetrics("", cpuPct, dtSec, out);
    }

    for (const auto &[dev, ns] : curNet_) {
        prevNet_[dev] = {ns.rxBytes, ns.txBytes, true};
    }
    for (const auto &[dev, io] : curDiskIo_) {
        prevDiskIo_[dev] = io;
    }
}

// ---------------- HaProtocol ----------------

void HaProtocol::configure(const std::string &token, const std::vector<std::string> &watchedEntities) {
    token_ = token;
    watched_.clear();
    for (const auto &e : watchedEntities) {
        if (!e.empty()) watched_.insert(e);
    }
    authFailed_ = false;
    connected_ = false;
    authenticated_ = false;
    lastError_.clear();
}

void HaProtocol::onConnected() {
    authenticated_ = false;
    connected_ = false;
    lastError_.clear();
}

void HaProtocol::onDisconnected() {
    connected_ = false;
    authenticated_ = false;
}

// A state as a number or bool; text ("unavailable", "home", "sunny") is an empty value.
static SnapshotValue haStateValue(const char *text) {
    std::string_view t = text;
    while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.remove_prefix(1);
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.remove_suffix(1);
    if (t == "on" || t == "true") return SnapshotValue::fromBool(true);
    if (t == "off" || t == "false") return SnapshotValue::fromBool(false);
    if (!t.empty() && t.size() < 32) {
        char buf[32];
        t.copy(buf, t.size());
        buf[t.size()] = '\0';
        char *end = nullptr;
        const double v = std::strtod(buf, &end);
        if (end == buf + t.size() && std::isfinite(v)) return SnapshotValue::fromDouble(v);
    }
    return SnapshotValue{};
}

static bool applyHaStateAndAttrs(const std::string &entityId,
                                 const cJSON *st,
                                 const cJSON *attrs,
                                 Snapshot &states) {
    bool changed = false;
    const std::string baseKey = "ha." + entityId;
    if (cJSON_IsString(st) && st->valuestring) {
        changed |= states.setIfChanged(baseKey, haStateValue(st->valuestring));
        const WeatherCondition cond = weatherConditionFromText(st->valuestring);
        const std::string condKey = baseKey + ".condition";
        if (cond != WeatherCondition::None) {
            changed |= states.setIfChanged(condKey, SnapshotValue::fromDouble(static_cast<double>(cond)));
        } else if (states.contains(condKey)) {
            states.erase(condKey);
            changed = true;
        }
    } else if (cJSON_IsNumber(st)) {
        changed |= states.setIfChanged(baseKey, SnapshotValue::fromDouble(st->valuedouble));
    } else if (cJSON_IsBool(st)) {
        changed |= states.setIfChanged(baseKey, SnapshotValue::fromBool(cJSON_IsTrue(st)));
    }

    if (cJSON_IsObject(attrs)) {
        for (const cJSON *a = attrs->child; a != nullptr; a = a->next) {
            if (!a->string) continue;
            if (cJSON_IsString(a) && a->valuestring) {
                if (!isHaUnitAttribute(a->string)) continue;  // friendly_name, icon, attribution, ...
                const int unit = haUnitCode(a->valuestring);
                if (unit == 0) continue;
                changed |= states.setIfChanged(baseKey + "." + a->string, SnapshotValue::fromDouble(unit));
            } else if (cJSON_IsNumber(a)) {
                changed |= states.setIfChanged(baseKey + "." + a->string, SnapshotValue::fromDouble(a->valuedouble));
            } else if (cJSON_IsBool(a)) {
                changed |= states.setIfChanged(baseKey + "." + a->string, SnapshotValue::fromBool(cJSON_IsTrue(a)));
            }
        }
    }
    return changed;
}

static bool applyHaEntity(const cJSON *stateObj,
                          const std::unordered_set<std::string> &watched,
                          Snapshot &states) {
    if (!cJSON_IsObject(stateObj)) return false;
    const cJSON *entItem = cJSON_GetObjectItemCaseSensitive(stateObj, "entity_id");
    if (!cJSON_IsString(entItem) || !entItem->valuestring) return false;
    const std::string entityId = entItem->valuestring;
    if (!watched.empty() && watched.find(entityId) == watched.end()) return false;

    return applyHaStateAndAttrs(entityId,
                                cJSON_GetObjectItemCaseSensitive(stateObj, "state"),
                                cJSON_GetObjectItemCaseSensitive(stateObj, "attributes"),
                                states);
}

bool HaProtocol::onTextMessage(const std::string &msg, std::vector<std::string> &outMessages) {
    cJSON *obj = cJSON_Parse(msg.c_str());
    if (!obj || !cJSON_IsObject(obj)) {
        cJSON_Delete(obj);
        return false;
    }

    const cJSON *typeItem = cJSON_GetObjectItemCaseSensitive(obj, "type");
    const std::string type = (cJSON_IsString(typeItem) && typeItem->valuestring) ? typeItem->valuestring : "";

    auto emitJson = [&](cJSON *root) {
        if (char *printed = cJSON_PrintUnformatted(root)) {
            outMessages.emplace_back(printed);
            cJSON_free(printed);
        }
        cJSON_Delete(root);
    };

    auto sendLegacyGetStatesAndSubscribe = [&]() {
        getStatesId_ = nextId_++;
        cJSON *gs = cJSON_CreateObject();
        cJSON_AddNumberToObject(gs, "id", getStatesId_);
        cJSON_AddStringToObject(gs, "type", "get_states");
        emitJson(gs);

        cJSON *sub = cJSON_CreateObject();
        cJSON_AddNumberToObject(sub, "id", nextId_++);
        cJSON_AddStringToObject(sub, "type", "subscribe_events");
        cJSON_AddStringToObject(sub, "event_type", "state_changed");
        emitJson(sub);
    };

    if (type == "auth_required") {
        cJSON *auth = cJSON_CreateObject();
        cJSON_AddStringToObject(auth, "type", "auth");
        cJSON_AddStringToObject(auth, "access_token", token_.c_str());
        emitJson(auth);
        cJSON_Delete(obj);
        return false;
    }

    if (type == "auth_ok") {
        authenticated_ = true;
        connected_ = true;
        getStatesId_ = -1;
        subEntitiesId_ = -1;

        if (!watched_.empty()) {
            // Use subscribe_entities filtered strictly to watched_ (~1-2 KB initial snapshot
            // instead of a 500 KB - 2 MB full get_states dump + house-wide event firehose).
            subEntitiesId_ = nextId_++;
            cJSON *sub = cJSON_CreateObject();
            cJSON_AddNumberToObject(sub, "id", subEntitiesId_);
            cJSON_AddStringToObject(sub, "type", "subscribe_entities");
            cJSON *arr = cJSON_CreateArray();
            for (const auto &ent : watched_) {
                cJSON_AddItemToArray(arr, cJSON_CreateString(ent.c_str()));
            }
            cJSON_AddItemToObject(sub, "entity_ids", arr);
            emitJson(sub);
        } else {
            sendLegacyGetStatesAndSubscribe();
        }

        cJSON_Delete(obj);
        return true;
    }

    if (type == "auth_invalid") {
        authFailed_ = true;
        connected_ = false;
        const cJSON *m = cJSON_GetObjectItemCaseSensitive(obj, "message");
        lastError_ = (cJSON_IsString(m) && m->valuestring) ? m->valuestring : "Authentication invalid";
        cJSON_Delete(obj);
        return false;
    }

    if (type == "result") {
        const cJSON *idItem = cJSON_GetObjectItemCaseSensitive(obj, "id");
        const cJSON *okItem = cJSON_GetObjectItemCaseSensitive(obj, "success");
        const int respId = cJSON_IsNumber(idItem) ? static_cast<int>(idItem->valuedouble) : -1;
        if (respId == subEntitiesId_ && !cJSON_IsTrue(okItem)) {
            // Fallback for very old Home Assistant (< 2022.4) without subscribe_entities
            subEntitiesId_ = -1;
            sendLegacyGetStatesAndSubscribe();
            cJSON_Delete(obj);
            return false;
        }
        if (respId == getStatesId_ && cJSON_IsTrue(okItem)) {
            bool changed = false;
            const cJSON *res = cJSON_GetObjectItemCaseSensitive(obj, "result");
            if (cJSON_IsArray(res)) {
                const int n = cJSON_GetArraySize(res);
                for (int i = 0; i < n; ++i) {
                    changed |= applyHaEntity(cJSON_GetArrayItem(res, i), watched_, states_);
                }
            }
            cJSON_Delete(obj);
            return changed;
        }
        cJSON_Delete(obj);
        return false;
    }

    if (type == "event") {
        const cJSON *idItem = cJSON_GetObjectItemCaseSensitive(obj, "id");
        const int evId = cJSON_IsNumber(idItem) ? static_cast<int>(idItem->valuedouble) : -1;
        const cJSON *ev = cJSON_GetObjectItemCaseSensitive(obj, "event");

        // Compact subscribe_entities payload ("a" = added initial states, "c" = delta changes)
        if (cJSON_IsObject(ev) && (evId == subEntitiesId_ || !cJSON_HasObjectItem(ev, "event_type"))) {
            bool changed = false;
            const cJSON *added = cJSON_GetObjectItemCaseSensitive(ev, "a");
            if (cJSON_IsObject(added)) {
                for (const cJSON *ent = added->child; ent != nullptr; ent = ent->next) {
                    if (!ent->string || !cJSON_IsObject(ent)) continue;
                    if (!watched_.empty() && watched_.find(ent->string) == watched_.end()) continue;
                    changed |= applyHaStateAndAttrs(
                        ent->string,
                        cJSON_GetObjectItemCaseSensitive(ent, "s"),
                        cJSON_GetObjectItemCaseSensitive(ent, "a"),
                        states_);
                }
            }
            const cJSON *changes = cJSON_GetObjectItemCaseSensitive(ev, "c");
            if (cJSON_IsObject(changes)) {
                for (const cJSON *ent = changes->child; ent != nullptr; ent = ent->next) {
                    if (!ent->string || !cJSON_IsObject(ent)) continue;
                    if (!watched_.empty() && watched_.find(ent->string) == watched_.end()) continue;
                    const cJSON *plus = cJSON_GetObjectItemCaseSensitive(ent, "+");
                    const cJSON *src = cJSON_IsObject(plus) ? plus : ent;
                    changed |= applyHaStateAndAttrs(
                        ent->string,
                        cJSON_GetObjectItemCaseSensitive(src, "s"),
                        cJSON_GetObjectItemCaseSensitive(src, "a"),
                        states_);
                }
            }
            cJSON_Delete(obj);
            return changed;
        }

        const cJSON *evType = ev ? cJSON_GetObjectItemCaseSensitive(ev, "event_type") : nullptr;
        if (cJSON_IsString(evType) && evType->valuestring &&
            std::string(evType->valuestring) == "state_changed") {
            const cJSON *data = cJSON_GetObjectItemCaseSensitive(ev, "data");
            const cJSON *newState = data ? cJSON_GetObjectItemCaseSensitive(data, "new_state") : nullptr;
            if (cJSON_IsObject(newState)) {
                const bool changed = applyHaEntity(newState, watched_, states_);
                cJSON_Delete(obj);
                return changed;
            }
        }
    }

    cJSON_Delete(obj);
    return false;
}

std::string HaProtocol::buildCallService(const std::string &domain,
                                         const std::string &service,
                                         const std::string &entityId,
                                         const std::string &serviceDataJson) {
    if (!connected_ || !authenticated_) return {};
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddNumberToObject(msg, "id", nextId_++);
    cJSON_AddStringToObject(msg, "type", "call_service");
    cJSON_AddStringToObject(msg, "domain", domain.c_str());
    cJSON_AddStringToObject(msg, "service", service.c_str());
    if (!entityId.empty()) {
        cJSON *target = cJSON_CreateObject();
        cJSON_AddStringToObject(target, "entity_id", entityId.c_str());
        cJSON_AddItemToObject(msg, "target", target);
    }
    if (!serviceDataJson.empty() && serviceDataJson != "{}") {
        if (cJSON *sd = cJSON_Parse(serviceDataJson.c_str())) {
            cJSON_AddItemToObject(msg, "service_data", sd);
        }
    }
    std::string out;
    if (char *printed = cJSON_PrintUnformatted(msg)) {
        out = printed;
        cJSON_free(printed);
    }
    cJSON_Delete(msg);
    return out;
}

void HaProtocol::mergeIntoSnapshot(Snapshot &out) const {
    out.set("ha._connected", connected_);  // e.g. a sensor_dot showing the link
    out.mergeFrom(states_);
}

}  // namespace yad
