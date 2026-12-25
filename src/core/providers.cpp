#include "yad/providers.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace yad {

void writeDiskUsage(Snapshot &out, KeyBuf<> &pfx, double usedBytes, double totalBytes) {
    if (totalBytes <= 0.0) return;
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    const double usedGb = std::max(0.0, usedBytes) / kGiB;
    const double totalGb = totalBytes / kGiB;
    out.set(pfx("used_pct"), std::clamp((100.0 * usedBytes) / totalBytes, 0.0, 100.0));
    out.set(pfx("used_gb"), usedGb);
    out.set(pfx("total_gb"), totalGb);
}

bool parseDiskSum(std::string_view spec, DiskSum &out) {
    out = DiskSum{};
    forEachSplit(spec, "+,", [&](std::string_view item) {
        if (!out.name.empty()) out.name += '+';
        out.name.append(item.data(), item.size());
        out.items.emplace_back(item);
    });
    return out.items.size() >= 2;
}

bool DiskSumTotals::Names::add(std::string_view s) {
    for (int i = 0; i < n; ++i) {
        if (name[i] == s) return false;
    }
    if (n == kMax) return false;
    name[n++] = s;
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

void DiskSumTotals::write(Snapshot &out, KeyBuf<> &pfx) const {
    if (fs_.n > 0) writeDiskUsage(out, pfx, used_, total_);
    if (disks_.n > 0) {
        out.set(pfx("rd_bps"), rd_);
        out.set(pfx("wr_bps"), wr_);
        out.set(pfx("max_bps"), max_);
    }
}

std::string_view diskOfPartition(std::string_view dev) {
    // LVM / device-mapper volumes (vg1/volume_1, mapper/root) are whole volumes, not partitions.
    if (dev.find('/') != std::string_view::npos) return dev;
    size_t end = dev.size();
    while (end > 0 && std::isdigit(static_cast<unsigned char>(dev[end - 1]))) --end;
    if (end == dev.size() || end == 0) return dev;  // no partition number
    // nvme0n1p3 / mmcblk0p1 / loop0p1: the disk name itself ends in a digit, partitions add "pN"
    if (dev[end - 1] == 'p' && end >= 2 && std::isdigit(static_cast<unsigned char>(dev[end - 2]))) {
        return dev.substr(0, end - 1);
    }
    // nvme0n1, mmcblk0, md127, dm-0 ... are whole devices already; sdb1 / vda2 / hdc1 are partitions
    for (std::string_view whole : {"nvme", "mmcblk", "loop", "md", "dm-", "nbd", "zram", "sr"}) {
        if (dev.substr(0, whole.size()) == whole) return dev;
    }
    return dev.substr(0, end);
}

// Throughput (bytes/s) at which a drive counts as fully busy: what it sustains under a real
// workload rather than its sequential peak.
double diskMaxBpsHint(std::string_view dev, bool rotational) {
    if (rotational) return 75e6;                   // HDD
    if (dev.substr(0, 4) == "nvme") return 300e6;  // NVMe SSD
    return 150e6;                                  // SATA SSD, SD / eMMC, USB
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

NodeExporterScratch::NodeExporterScratch() {
    fs.reserve(6);
    mounts.reserve(12);
    disks.reserve(8);
    nets.reserve(6);
    chips.reserve(6);
    labels.reserve(8);
    temps.reserve(12);
    gpus.reserve(1);
}

size_t NodeExporterScratch::bytes() const {
    return sizeof(*this) + fs.capacity() * sizeof(Fs) + mounts.capacity() * sizeof(Mount) +
           disks.capacity() * sizeof(Disk) + nets.capacity() * sizeof(Net) + chips.capacity() * sizeof(HwmonChip) +
           labels.capacity() * sizeof(HwmonLabel) + temps.capacity() * sizeof(HwmonTemp) +
           gpus.capacity() * sizeof(Gpu) + sizeof(line);
}

void NodeExporterScratch::clear() {
    fs.clear();
    mounts.clear();
    disks.clear();
    nets.clear();
    chips.clear();
    labels.clear();
    temps.clear();
    gpus.clear();
    lineLen = 0;
    lineTooLong = false;
}

namespace {

// The entry of `v` whose `field` is `name`; nullptr when there is none.
template <typename E, size_t N>
E *findEntry(std::vector<E> &v, TextBuf<N> E::*field, std::string_view name) {
    for (auto &e : v) {
        if ((e.*field) == name) return &e;
    }
    return nullptr;
}
template <typename E, size_t N>
const E *findEntry(const std::vector<E> &v, TextBuf<N> E::*field, std::string_view name) {
    for (const auto &e : v) {
        if ((e.*field) == name) return &e;
    }
    return nullptr;
}

// The same, added when missing; nullptr when the name is too long to keep.
template <typename E, size_t N>
E *findOrAdd(std::vector<E> &v, TextBuf<N> E::*field, std::string_view name) {
    if (E *e = findEntry(v, field, name)) return e;
    if (name.size() >= N) return nullptr;
    v.emplace_back();
    (v.back().*field) = name;
    return &v.back();
}

}  // namespace

void NodeExporterParser::reserve(size_t nets, size_t disks) {
    prevNet_.reserve(nets);
    prevDiskIo_.reserve(disks);
}

void NodeExporterParser::beginPoll(NodeExporterScratch *scratch) {
    if (scratch) {
        cur_ = scratch;
    } else if (!cur_) {
        if (!own_) own_ = std::make_unique<NodeExporterScratch>();
        cur_ = own_.get();
    }
    cur_->clear();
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
    rootDev_.clear();
    cpuTempC_ = -1.0;
    thermalZoneCpuTempC_ = -1.0;
    cpuTempPriority_ = 99;
    sawVoltAlarm_ = false;
    voltAlarm_ = false;
    sawBtrfs_ = false;
    btrfsErrors_ = 0.0;
    sawSystemdFailed_ = false;
    systemdFailed_ = 0.0;
    sawSystemdUnitState_ = false;
    systemdUnexpectedFailed_ = 0.0;
    sawMd_ = false;
    mdDegraded_ = mdFailed_ = mdActive_ = mdRequired_ = 0.0;
    bootTimeSec_ = -1.0;
    scrapeTimeSec_ = -1.0;
    driveTempMaxC_ = -1.0;
    gpuUtilPct_ = -1.0;
    gpuTempC_ = -1.0;
    gpuMemUsedBytes_ = -1.0;
    gpuMemTotalBytes_ = -1.0;
    gpuMemFreeBytes_ = -1.0;
}

NodeExporterScratch *NodeExporterParser::releaseScratch() {
    NodeExporterScratch *s = (cur_ == own_.get()) ? nullptr : cur_;
    cur_ = nullptr;
    return s;
}

void NodeExporterParser::forgetHistory() {
    prevNet_.clear();
    prevDiskIo_.clear();
    autoNetDev_.clear();
    prevTimeSec_ = -1.0;
    prevCpuTotal_ = 0.0;
    prevCpuIdle_ = 0.0;
    hasPrevCpu_ = false;
    pollSeq_ = 0;
    lastSlowestMs_ = -1.0;
    lastSlowestName_.clear();
}

void NodeExporterParser::feed(const char *data, size_t len) {
    if (!data || len == 0 || !cur_) return;
    NodeExporterScratch &t = *cur_;
    std::string_view sv(data, len);

    // A line carried over from the previous read: complete it first.
    if (t.lineLen > 0 || t.lineTooLong) {
        const size_t nl = sv.find('\n');
        const size_t take = nl == std::string_view::npos ? sv.size() : nl;
        if (!t.lineTooLong && take <= sizeof(t.line) - t.lineLen) {
            std::memcpy(t.line + t.lineLen, sv.data(), take);
            t.lineLen += take;
        } else {
            t.lineTooLong = true;
        }
        if (nl == std::string_view::npos) return;
        if (!t.lineTooLong) {
            std::string_view completed(t.line, t.lineLen);
            if (!completed.empty() && completed.back() == '\r') completed.remove_suffix(1);
            processLine(completed);
        }
        t.lineLen = 0;
        t.lineTooLong = false;
        sv.remove_prefix(nl + 1);
    }

    // Complete lines are parsed where they are.
    while (!sv.empty()) {
        const size_t nl = sv.find('\n');
        if (nl == std::string_view::npos) {
            if (sv.size() <= sizeof(t.line)) {
                std::memcpy(t.line, sv.data(), sv.size());
                t.lineLen = sv.size();
            } else {
                t.lineTooLong = true;
            }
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
    NodeExporterScratch &t = tables();
    using S = NodeExporterScratch;

    if (name == "node_scrape_collector_duration_seconds") {
        if (val > curSlowestSec_) {
            curSlowestSec_ = val;
            std::string_view c;
            if (extractLabel(labels, "collector", c)) curSlowestName_ = c;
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
        S::Disk *d = findOrAdd(t.disks, &S::Disk::dev, dev);
        if (!d) return;
        if (extractLabel(labels, "serial", serial) && !serial.empty()) d->serial.trySet(serial);
        if (extractLabel(labels, "rotational", rot)) d->rotational = (rot == "1");
        return;
    }

    // Textfile metric (e.g. Synology DSM syno_spindown): 1 while the drive is spun down.
    if (name == "node_disk_spun_down") {
        std::string_view dev, serial;
        if (!extractLabel(labels, "device", dev)) return;
        S::Disk *d = findOrAdd(t.disks, &S::Disk::dev, dev);
        if (!d) return;
        d->hasSpunDown = true;
        d->spunDown = val > 0.5;
        if (d->serial.empty() && extractLabel(labels, "serial", serial) && !serial.empty()) d->serial.trySet(serial);
        return;
    }

    if (name == "node_disk_read_bytes_total" || name == "node_disk_written_bytes_total") {
        std::string_view dev;
        if (!extractLabel(labels, "device", dev)) return;
        S::Disk *d = findOrAdd(t.disks, &S::Disk::dev, dev);
        if (!d) return;
        d->hasIo = true;
        if (name == "node_disk_read_bytes_total") d->rdBytes = val;
        else d->wrBytes = val;
        return;
    }

    if (name == "node_filesystem_size_bytes" || name == "node_filesystem_avail_bytes" ||
        name == "node_filesystem_free_bytes") {
        std::string_view dev;
        // Per-partition sizes; btrfs subvolumes repeat the same device, which just overwrites.
        if (extractLabel(labels, "device", dev) && dev.substr(0, 5) == "/dev/") {
            if (S::Fs *fs = findOrAdd(t.fs, &S::Fs::dev, dev.substr(5))) {
                if (name == "node_filesystem_size_bytes") fs->sizeBytes = val;
                else if (name == "node_filesystem_free_bytes") fs->freeBytes = val;
            }
        }
        if (name == "node_filesystem_free_bytes") return;
        std::string_view mp, fstype;
        if (extractLabel(labels, "mountpoint", mp) && !mp.empty() && mp != "/") {
            // Other mountpoints by path: disk./volume1.* (same naming as the local source).
            if (S::Mount *m = findOrAdd(t.mounts, &S::Mount::path, mp)) {
                if (name == "node_filesystem_size_bytes") m->sizeBytes = val;
                else m->availBytes = val;
                if (m->dev.empty() && dev.substr(0, 5) == "/dev/") m->dev.trySet(dev.substr(5));
            }
        }
        if (mp == "/") {
            extractLabel(labels, "fstype", fstype);
            if (fstype != "rootfs" && fstype != "tmpfs") {
                if (rootDev_.empty() && dev.substr(0, 5) == "/dev/") rootDev_.trySet(dev.substr(5));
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
            if (S::HwmonChip *c = findOrAdd(t.chips, &S::HwmonChip::chip, chip)) c->name = chipName;
        }
        return;
    }

    if (name == "node_hwmon_sensor_label") {
        std::string_view chip, sensor, lbl;
        if (extractLabel(labels, "chip", chip) && extractLabel(labels, "sensor", sensor) &&
            extractLabel(labels, "label", lbl) && chip.size() < sizeof(S::HwmonLabel::chip.s) &&
            sensor.size() < sizeof(S::HwmonLabel::sensor.s)) {
            S::HwmonLabel *l = nullptr;
            for (auto &e : t.labels) {
                if (e.chip == chip && e.sensor == sensor) {
                    l = &e;
                    break;
                }
            }
            if (!l) {
                l = &t.labels.emplace_back();
                l->chip = chip;
                l->sensor = sensor;
            }
            l->label = lbl;
        }
        return;
    }

    if (name == "node_hwmon_temp_celsius") {
        std::string_view chip, sensor;
        extractLabel(labels, "chip", chip);
        extractLabel(labels, "sensor", sensor);
        if (chip.size() >= sizeof(S::HwmonTemp::chip.s) || sensor.size() >= sizeof(S::HwmonTemp::sensor.s)) return;
        S::HwmonTemp &h = t.temps.emplace_back();
        h.chip = chip;
        h.sensor = sensor;
        h.val = val;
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

    if (name == "node_systemd_unit_state") {
        if (systemdIgnore_.empty()) return;
        std::string_view state, unit;
        if (extractLabel(labels, "state", state) && state == "failed" &&
            extractLabel(labels, "name", unit)) {
            sawSystemdUnitState_ = true;
            if (val > 0.5) {
                const bool ignored = std::any_of(systemdIgnore_.begin(), systemdIgnore_.end(),
                                                 [&](const std::string &u) { return u == unit; });
                if (!ignored) systemdUnexpectedFailed_ += 1.0;
            }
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
        name == "node_network_transmit_bytes_total" || name == "node_network_speed_bytes") {
        std::string_view dev;
        if (!extractLabel(labels, "device", dev) || dev.empty() || dev == "lo") return;
        S::Net *ns = findOrAdd(t.nets, &S::Net::dev, dev);
        if (!ns) return;
        if (name == "node_network_up") { ns->up = (val > 0.5); ns->hasUp = true; }
        else if (name == "node_network_receive_bytes_total") { ns->rxBytes = val; ns->hasRx = true; }
        else if (name == "node_network_transmit_bytes_total") { ns->txBytes = val; ns->hasTx = true; }
        else if (val > 0.0) { ns->speedBytes = val; }
        return;
    }

    // IP-level byte counters (netstat collector) as the pseudo interface "ip": a fallback for NICs
    // whose own byte counters are broken (e.g. Synology DSM eth0 tx_bytes).
    if (name == "node_netstat_IpExt_InOctets" || name == "node_netstat_IpExt_OutOctets") {
        S::Net *ns = findOrAdd(t.nets, &S::Net::dev, "ip");
        if (name == "node_netstat_IpExt_InOctets") { ns->rxBytes = val; ns->hasRx = true; }
        else { ns->txBytes = val; ns->hasTx = true; }
        return;
    }

    if (name.size() > 9 && name.substr(0, 9) == "node_gpu_") {
        std::string_view gpuIdx = "0";
        extractLabel(labels, "gpu", gpuIdx);
        S::Gpu *g = findOrAdd(t.gpus, &S::Gpu::idx, gpuIdx);
        if (!g) return;
        if (name == "node_gpu_suspended") {
            g->suspended = (val > 0.5) ? 1 : 0;
        } else if (name == "node_gpu_utilization_ratio") {
            g->utilPct = val * 100.0;
        } else if (name == "node_gpu_memory_used_bytes") {
            g->memUsedBytes = val;
        } else if (name == "node_gpu_memory_total_bytes") {
            g->memTotalBytes = val;
        } else if (name == "node_gpu_temperature_celsius") {
            g->tempC = val;
        } else if (name == "node_gpu_power_watts") {
            g->powerW = val;
        } else if (name == "node_gpu_power_limit_watts") {
            g->powerLimitW = val;
        } else if (name == "node_gpu_memory_utilization_ratio") {
            g->memUtilPct = val * 100.0;
        } else if (name == "node_gpu_encoder_utilization_ratio") {
            g->encPct = val * 100.0;
        } else if (name == "node_gpu_decoder_utilization_ratio") {
            g->decPct = val * 100.0;
        } else if (name == "node_gpu_fan_speed_ratio") {
            g->fanPct = val * 100.0;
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

bool isVirtualNetDevice(std::string_view d) {
    if (d == "ip") return true;  // node_exporter's IP-level counters (netstat), not a NIC
    static const char *const kPrefixes[] = {"lo", "docker", "veth", "br-", "virbr", "wg", "tun", "tap",
                                            "vmnet", "vboxnet", "zt", "tailscale", "cni", "flannel",
                                            "cali", "dummy", "ifb", "sit", "ip6tnl", "gre", "podman", "lxc"};
    for (const char *p : kPrefixes) {
        if (d.substr(0, std::strlen(p)) == p) return true;
    }
    return false;
}

void NodeExporterParser::computeRates(double dtSec) {
    NodeExporterScratch &t = tables();
    for (auto &n : t.nets) {
        n.rxBps = n.txBps = 0.0;
        if (const PrevCounters *prev = findEntry(prevNet_, &PrevCounters::dev, n.dev.view())) {
            if (n.hasRx && prev->a >= 0.0) n.rxBps = counterRate(n.rxBytes, prev->a, dtSec);
            if (n.hasTx && prev->b >= 0.0) n.txBps = counterRate(n.txBytes, prev->b, dtSec);
        }
    }
    for (auto &d : t.disks) {
        if (!d.hasIo) continue;
        d.rdBps = d.wrBps = 0.0;
        if (const PrevCounters *prev = findEntry(prevDiskIo_, &PrevCounters::dev, d.dev.view())) {
            if (d.rdBytes >= 0.0 && prev->a >= 0.0 && d.rdBytes >= prev->a) d.rdBps = (d.rdBytes - prev->a) / dtSec;
            if (d.wrBytes >= 0.0 && prev->b >= 0.0 && d.wrBytes >= prev->b) d.wrBps = (d.wrBytes - prev->b) / dtSec;
        }
        d.maxBps = diskMaxBpsHint(d.dev.view(), d.rotational);
    }
}

void NodeExporterParser::writeMetrics(std::string_view pfx, double cpuPct, Snapshot &out) const {
    const NodeExporterScratch &t = tables();
    using S = NodeExporterScratch;
    // Two buffers for every key: this runs deep in the stack, under the scrape's read buffer.
    KeyBuf k(pfx);  // <pfx>...
    KeyBuf sub;     // <pfx>disk.<name>. and the like, set anew for each
    out.set(k("_seq"), static_cast<double>(pollSeq_));
    if (sawCpu_) out.set(k("cpu.total"), cpuPct);
    // From the sensors (hwmon, thermal_zone), so also from a scrape without the cpu collector: an
    // exporter that only reads sensors for another one's cpu card ("temp_exporter").
    if (cpuTempC_ >= 0.0) out.set(k("cpu.temp"), cpuTempC_);

    if (sawLoad_) {
        const int nCpu = std::max(1, cpuIdleCount_);
        const double load1 = std::max(0.0, load1_ - loadBaseline_);
        const double loadPct = std::clamp((100.0 * load1) / static_cast<double>(nCpu), 0.0, 100.0);
        out.set(k("load.1m"), load1);
        out.set(k("load.pct"), loadPct);
        const double freqHz = (maxCpuFreqHz_ >= 1e8) ? maxCpuFreqHz_ : fallbackCpuFreqHz_;
        if (freqHz >= 1e8) out.set(k("cpu.freq_hz"), freqHz);
    }

    if (sawMem_ && memTotalBytes_ > 0.0) {
        const double availBytes = memAvailBytes_ >= 0.0 ? memAvailBytes_ : memFreeCacheBytes_;
        const double usedBytes = std::max(0.0, memTotalBytes_ - availBytes);
        const double pct = (100.0 * usedBytes) / memTotalBytes_;
        const double usedGb = usedBytes / (1024.0 * 1024.0 * 1024.0);
        const double totalGb = memTotalBytes_ / (1024.0 * 1024.0 * 1024.0);
        out.set(k("mem.used_pct"), pct);
        out.set(k("mem.used_gb"), usedGb);
        out.set(k("mem.total_gb"), totalGb);

        if (swapTotalBytes_ > 0.0) {
            const double swapUsed = std::max(0.0, swapTotalBytes_ - swapFreeBytes_);
            const double swapPct = (100.0 * swapUsed) / swapTotalBytes_;
            const double sUsedGb = swapUsed / (1024.0 * 1024.0 * 1024.0);
            const double sTotalGb = swapTotalBytes_ / (1024.0 * 1024.0 * 1024.0);
            out.set(k("swap.used_pct"), swapPct);
            out.set(k("swap.used_gb"), sUsedGb);
            out.set(k("swap.total_gb"), sTotalGb);
        } else {
            out.set(k("swap.used_pct"), 0.0);
            out.set(k("swap.total_gb"), 0.0);  // the detail line shows "0G"
        }
    }

    if (sawFsRootSize_ && sawFsRootAvail_ && fsRootSizeBytes_ > 0.0) {
        writeDiskUsage(out, sub.set(pfx, "disk."), fsRootSizeBytes_ - fsRootAvailBytes_, fsRootSizeBytes_);
    }

    // Per whole disk, all mounted partitions summed: disk.<kernel name>.* and, when the
    // exporter has node_disk_info, the stable disk.<serial>.* (udev ID_SERIAL_SHORT).
    auto usable = [](const S::Fs &fs) { return fs.sizeBytes > 0.0 && fs.freeBytes >= 0.0; };
    for (size_t i = 0; i < t.fs.size(); ++i) {
        if (!usable(t.fs[i])) continue;
        const std::string_view disk = diskOfPartition(t.fs[i].dev.view());
        bool done = false;  // summed with an earlier partition of the disk
        for (size_t j = 0; j < i && !done; ++j) done = usable(t.fs[j]) && diskOfPartition(t.fs[j].dev.view()) == disk;
        if (done) continue;
        double used = 0.0, total = 0.0;
        for (size_t j = i; j < t.fs.size(); ++j) {
            if (usable(t.fs[j]) && diskOfPartition(t.fs[j].dev.view()) == disk) {
                used += t.fs[j].sizeBytes - t.fs[j].freeBytes;
                total += t.fs[j].sizeBytes;
            }
        }
        writeDiskUsage(out, sub.set(pfx, "disk.", disk, "."), used, total);
        const S::Disk *d = findEntry(t.disks, &S::Disk::dev, disk);
        if (d && !d->serial.empty()) writeDiskUsage(out, sub.set(pfx, "disk.", d->serial.view(), "."), used, total);
    }

    for (const auto &m : t.mounts) {
        if (m.sizeBytes > 0.0 && m.availBytes >= 0.0) {
            writeDiskUsage(out, sub.set(pfx, "disk.", m.path.view(), "."), m.sizeBytes - m.availBytes, m.sizeBytes);
        }
    }

    // Drive power state, disk.<kernel name|serial>.spinning, and throughput,
    // disk.<kernel name|serial>.{rd_bps,wr_bps,max_bps}
    bool sawWholeDiskIo = false;
    double maxDiskBps = 0.0;
    double maxDiskPct = 0.0;
    for (const auto &d : t.disks) {
        if (d.hasIo) {
            const std::string_view dev = d.dev.view();
            // Virtual devices, and stacked ones (md RAID, device-mapper / LVM / LUKS) whose member
            // drives are counted already: their nominal max would misjudge the drives beneath.
            const bool isVirtual = dev.substr(0, 4) == "loop" || dev.substr(0, 3) == "ram" ||
                                   dev.substr(0, 4) == "zram" || dev.substr(0, 2) == "sr" ||
                                   dev.substr(0, 3) == "nbd" || dev.substr(0, 2) == "md" ||
                                   dev.substr(0, 3) == "dm-" || dev.find('/') != std::string_view::npos;
            if (!isVirtual && diskOfPartition(dev) == dev) {
                sawWholeDiskIo = true;
                const double bps = d.rdBps + d.wrBps;
                if (bps > maxDiskBps) maxDiskBps = bps;
                if (d.maxBps > 0.0) {
                    const double pct = std::clamp((100.0 * bps) / d.maxBps, 0.0, 100.0);
                    if (pct > maxDiskPct) maxDiskPct = pct;
                }
            }
        }
        for (std::string_view name : {d.dev.view(), d.serial.view()}) {
            if (name.empty()) continue;
            sub.set(pfx, "disk.", name, ".");
            if (d.hasSpunDown) out.set(sub("spinning"), !d.spunDown);
            if (d.hasIo) {
                out.set(sub("rd_bps"), d.rdBps);
                out.set(sub("wr_bps"), d.wrBps);
                out.set(sub("max_bps"), d.maxBps);
            }
        }
    }
    if (sawWholeDiskIo) {
        out.set(k("disk.all_max_bps"), maxDiskBps);
        out.set(k("disk.all_max_pct"), maxDiskPct);
    }

    // Disk sums ("/+/volume1"): each filesystem and each disk once, however many items name it.
    for (const DiskSum &sum : diskSums_) {
        DiskSumTotals tot;
        auto addDiskIo = [&](std::string_view disk) {
            const S::Disk *d = findEntry(t.disks, &S::Disk::dev, disk);
            if (d && d->hasIo) tot.addDisk(disk, d->rdBps, d->wrBps, d->maxBps);
        };
        for (const std::string &item : sum.items) {
            if (item == "/" && !rootDev_.empty()) {
                if (sawFsRootSize_ && sawFsRootAvail_) tot.addFs(rootDev_.view(), fsRootSizeBytes_ - fsRootAvailBytes_, fsRootSizeBytes_);
                addDiskIo(diskOfPartition(rootDev_.view()));
            } else if (!item.empty() && item[0] == '/') {
                const S::Mount *m = findEntry(t.mounts, &S::Mount::path, item);
                if (!m || m->dev.empty()) continue;
                if (m->sizeBytes > 0.0 && m->availBytes >= 0.0) {
                    tot.addFs(m->dev.view(), m->sizeBytes - m->availBytes, m->sizeBytes);
                }
                addDiskIo(diskOfPartition(m->dev.view()));
            } else {
                std::string_view disk = item;  // kernel name, or a serial
                if (const S::Disk *d = findEntry(t.disks, &S::Disk::serial, item)) disk = d->dev.view();
                for (const auto &fs : t.fs) {
                    if (usable(fs) && diskOfPartition(fs.dev.view()) == disk) {
                        tot.addFs(fs.dev.view(), fs.sizeBytes - fs.freeBytes, fs.sizeBytes);
                    }
                }
                addDiskIo(disk);
            }
        }
        tot.write(out, sub.set(pfx, "disk.", sum.name, "."));
    }

    if (sawVoltAlarm_) {
        out.set(k("health.volt_ok"), !voltAlarm_);
    }
    if (sawBtrfs_) {
        out.set(k("health.btrfs_ok"), btrfsErrors_ < 0.5);
    }
    if (!systemdIgnore_.empty() && sawSystemdUnitState_) {
        out.set(k("health.systemd_ok"), systemdUnexpectedFailed_ < 0.5);
    } else if (sawSystemdFailed_) {
        out.set(k("health.systemd_ok"), systemdFailed_ < 0.5);
    }
    if (sawMd_) {
        // OK = no array degraded and no failed member; the health.md detail line shows "5/5".
        out.set(k("health.md_ok"), mdDegraded_ < 0.5 && mdFailed_ < 0.5);
        out.set(k("health.md_active"), mdActive_);
        out.set(k("health.md_required"), mdRequired_);
    }
    if (bootTimeSec_ > 0.0 && scrapeTimeSec_ > bootTimeSec_) {
        const long up = static_cast<long>(scrapeTimeSec_ - bootTimeSec_);
        out.set(k("sys.uptime_s"), static_cast<double>(up));  // the "sys.uptime" detail line
    }
    if (driveTempMaxC_ >= 0.0) out.set(k("drives.temp_max"), driveTempMaxC_);

    double allNetRxBps = 0.0, allNetTxBps = 0.0;
    double maxNetBps = 0.0, maxNetPct = 0.0;
    bool allNetUp = false, sawPhysNet = false;
    for (const auto &n : t.nets) {
        sub.set(pfx, "net.", n.dev.view(), ".");
        const bool isUp = n.hasUp ? n.up : true;
        out.set(sub("up"), isUp);
        out.set(sub("rx_bps"), n.rxBps);
        out.set(sub("tx_bps"), n.txBps);
        if (!isVirtualNetDevice(n.dev.view())) {
            sawPhysNet = true;
            allNetUp = allNetUp || isUp;
            allNetRxBps += n.rxBps;
            allNetTxBps += n.txBps;
            const double nicBps = std::max(n.rxBps, n.txBps);
            if (nicBps > maxNetBps) maxNetBps = nicBps;
            // Wi-Fi (wlan0, wlp3s0, ...): 300 Mbit/s is full activity whatever rate the driver
            // reports; wired links use their negotiated speed, else 1 Gbps.
            const bool isWifi = n.dev.view().substr(0, 2) == "wl";
            const double linkBps = isWifi ? 37.5e6 : (n.speedBytes > 0.0) ? n.speedBytes : 125e6;
            const double pct = std::clamp((100.0 * nicBps) / linkBps, 0.0, 100.0);
            if (pct > maxNetPct) maxNetPct = pct;
        }
        if (n.dev == autoNetDev_.view()) {
            // "auto" alias: the host's main physical interface, for cards that don't know its name.
            sub.set(pfx, "net.auto.");
            out.set(sub("up"), isUp);
            out.set(sub("rx_bps"), n.rxBps);
            out.set(sub("tx_bps"), n.txBps);
        }
    }
    if (sawPhysNet) {
        sub.set(pfx, "net.all.");
        out.set(sub("up"), allNetUp);
        out.set(sub("rx_bps"), allNetRxBps);
        out.set(sub("tx_bps"), allNetTxBps);
        out.set(k("net.all_max_bps"), maxNetBps);
        out.set(k("net.all_max_pct"), maxNetPct);
    }

    if (!t.gpus.empty()) {
        bool hasGpuMax = false;
        double gpuMaxPct = 0.0;
        for (const auto &g : t.gpus) {
            sub.set(pfx, "gpu.", g.idx.view(), ".");
            double memPct = -1.0;
            out.set(sub("suspended"), g.suspended != 0);
            if (g.utilPct >= 0.0) {
                out.set(sub("util"), g.utilPct);
                if (g.tempC >= 0.0) out.set(sub("temp"), g.tempC);
            }
            if (g.memUsedBytes >= 0.0 && g.memTotalBytes > 0.0) {
                const double pct = (100.0 * g.memUsedBytes) / g.memTotalBytes;
                const double usedGb = g.memUsedBytes / (1024.0 * 1024.0 * 1024.0);
                const double totalGb = g.memTotalBytes / (1024.0 * 1024.0 * 1024.0);
                memPct = pct;
                out.set(sub("mem_pct"), pct);
                out.set(sub("mem_used_gb"), usedGb);
                out.set(sub("mem_total_gb"), totalGb);
            }
            if (g.suspended == 0) {
                if (g.utilPct >= 0.0) { gpuMaxPct = std::max(gpuMaxPct, g.utilPct); hasGpuMax = true; }
                if (memPct >= 0.0) { gpuMaxPct = std::max(gpuMaxPct, memPct); hasGpuMax = true; }
            }
            if (g.powerW >= 0.0) {
                out.set(sub("power_w"), g.powerW);
                if (g.powerLimitW > 0.0) {
                    out.set(sub("power_limit_w"), g.powerLimitW);
                    out.set(sub("power_pct"), (100.0 * g.powerW) / g.powerLimitW);
                }
            }
            if (g.memUtilPct >= 0.0) out.set(sub("mem_util"), g.memUtilPct);
            if (g.encPct >= 0.0) out.set(sub("enc_pct"), g.encPct);
            if (g.decPct >= 0.0) out.set(sub("dec_pct"), g.decPct);
            if (g.fanPct >= 0.0) out.set(sub("fan_pct"), g.fanPct);

            if (g.idx == "0") {
                out.set(k("gpu.suspended"), g.suspended != 0);
                if (g.utilPct >= 0.0) out.set(k("gpu.util"), g.utilPct);
                if (g.tempC >= 0.0) out.set(k("gpu.temp"), g.tempC);
                if (g.memUsedBytes >= 0.0 && g.memTotalBytes > 0.0) {
                    out.set(k("gpu.mem_pct"), memPct);
                    out.set(k("gpu.mem_used_gb"), g.memUsedBytes / (1024.0 * 1024.0 * 1024.0));
                    out.set(k("gpu.mem_total_gb"), g.memTotalBytes / (1024.0 * 1024.0 * 1024.0));
                }
                if (g.powerW >= 0.0) {
                    out.set(k("gpu.power_w"), g.powerW);
                    if (g.powerLimitW > 0.0) out.set(k("gpu.power_limit_w"), g.powerLimitW);
                }
            }
        }
        if (hasGpuMax) out.set(k("gpu.max_pct"), std::clamp(gpuMaxPct, 0.0, 100.0));
    } else {
        bool hasGpuMax = false;
        double gpuMaxPct = 0.0;
        if (gpuUtilPct_ >= 0.0) {
            out.set(k("gpu.util"), gpuUtilPct_);
            gpuMaxPct = std::max(gpuMaxPct, gpuUtilPct_);
            hasGpuMax = true;
        }
        if (gpuTempC_ >= 0.0) out.set(k("gpu.temp"), gpuTempC_);

        if (gpuMemUsedBytes_ >= 0.0 && (gpuMemTotalBytes_ > 0.0 || gpuMemFreeBytes_ >= 0.0)) {
            const double total = (gpuMemTotalBytes_ > 0.0) ? gpuMemTotalBytes_ : (gpuMemUsedBytes_ + gpuMemFreeBytes_);
            if (total > 0.0) {
                const double pct = (100.0 * gpuMemUsedBytes_) / total;
                const double usedGb = gpuMemUsedBytes_ / (1024.0 * 1024.0 * 1024.0);
                const double totalGb = total / (1024.0 * 1024.0 * 1024.0);
                out.set(k("gpu.mem_pct"), pct);
                out.set(k("gpu.mem_used_gb"), usedGb);
                out.set(k("gpu.mem_total_gb"), totalGb);
                gpuMaxPct = std::max(gpuMaxPct, pct);
                hasGpuMax = true;
            }
        }
        if (hasGpuMax) out.set(k("gpu.max_pct"), std::clamp(gpuMaxPct, 0.0, 100.0));
    }
}

void NodeExporterParser::pickAutoNetDevice() {
    // Keep the current choice while it exists and is up, so the card doesn't hop between NICs.
    const auto &nets = tables().nets;
    if (const auto *n = findEntry(nets, &NodeExporterScratch::Net::dev, autoNetDev_.view()); n && (!n->hasUp || n->up)) {
        return;
    }
    std::string_view best;
    double bestBytes = -1.0;
    bool bestUp = false;
    for (const auto &n : nets) {
        if (isVirtualNetDevice(n.dev.view())) continue;
        const bool up = !n.hasUp || n.up;
        const double bytes = n.rxBytes + n.txBytes;
        if ((up && !bestUp) || (up == bestUp && bytes > bestBytes)) {
            best = n.dev.view();
            bestBytes = bytes;
            bestUp = up;
        }
    }
    if (!best.empty()) autoNetDev_ = best;
}

void NodeExporterParser::endPoll(double nowSec, Snapshot &out, bool alsoWriteUnprefixed) {
    if (!cur_) beginPoll();
    if (cur_->lineLen > 0 && !cur_->lineTooLong) {
        std::string_view last(cur_->line, cur_->lineLen);
        if (last.back() == '\r') last.remove_suffix(1);
        processLine(last);
    }
    cur_->lineLen = 0;
    cur_->lineTooLong = false;
    NodeExporterScratch &t = tables();
    lastSlowestMs_ = (curSlowestSec_ >= 0.0) ? curSlowestSec_ * 1000.0 : -1.0;
    lastSlowestName_ = curSlowestName_.view();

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

    for (const auto &ht : t.temps) {
        const NodeExporterScratch::HwmonChip *chip = findEntry(t.chips, &NodeExporterScratch::HwmonChip::chip, ht.chip.view());
        const std::string_view resolved = chip ? chip->name.view() : ht.chip.view();
        int prio = 99;
        if (resolved.find("coretemp") != std::string_view::npos) prio = 0;
        else if (resolved.find("k10temp") != std::string_view::npos) prio = 1;
        else if (resolved.find("zenpower") != std::string_view::npos) prio = 2;
        else if (resolved.find("cpu_thermal") != std::string_view::npos || resolved.find("rp1_adc") != std::string_view::npos) prio = 2;
        else if (resolved.find("acpitz") != std::string_view::npos) prio = 3;
        if (prio == 99) {
            // Unknown chip (e.g. a vendor board driver like zyxel_sensors): trust a sensor labelled as the CPU.
            for (const auto &lb : t.labels) {
                if (lb.chip != ht.chip.view() || lb.sensor != ht.sensor.view()) continue;
                char lower[sizeof(lb.label.s)];
                const std::string_view src = lb.label.view();
                for (size_t i = 0; i < src.size(); ++i) {
                    lower[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(src[i])));
                }
                const std::string_view l(lower, src.size());
                if (l == "cpu" || l.substr(0, 4) == "cpu " || l.substr(0, 10) == "package id" ||
                    l == "tctl" || l == "tdie" || l == "soc") {
                    prio = 4;
                }
                break;
            }
        }
        const std::string_view sensor = ht.sensor.view();
        if (prio < 99 && (prio < cpuTempPriority_ ||
                          (prio == cpuTempPriority_ && (cpuTempC_ < 0.0 || sensor == "temp0" || sensor == "temp1")))) {
            if (prio < cpuTempPriority_ || cpuTempC_ < 0.0 || sensor == "temp0") {
                cpuTempPriority_ = prio;
                cpuTempC_ = ht.val;
            }
        }
        if (resolved == "drivetemp" && ht.val > driveTempMaxC_) driveTempMaxC_ = ht.val;
        if (gpuTempC_ < 0.0 && resolved.find("amdgpu") != std::string_view::npos && sensor == "temp1") {
            gpuTempC_ = ht.val;
        }
    }
    if (cpuTempC_ < 0.0 && thermalZoneCpuTempC_ >= 0.0) {
        cpuTempC_ = thermalZoneCpuTempC_;
    }

    pickAutoNetDevice();
    computeRates(dtSec);
    ++pollSeq_;
    writeMetrics(prefix_, cpuPct, out);
    if (alsoWriteUnprefixed && !prefix_.empty()) {
        writeMetrics("", cpuPct, out);
    }

    // This scrape's counters are the next one's baseline (the vectors keep their capacity).
    prevNet_.clear();
    for (const auto &n : t.nets) {
        PrevCounters &p = prevNet_.emplace_back();
        p.dev = n.dev.view();
        p.a = n.hasRx ? n.rxBytes : -1.0;  // -1: no counter to take a rate from
        p.b = n.hasTx ? n.txBytes : -1.0;
    }
    prevDiskIo_.clear();
    for (const auto &d : t.disks) {
        if (!d.hasIo) continue;
        PrevCounters &p = prevDiskIo_.emplace_back();
        p.dev = d.dev.view();
        p.a = d.rdBytes;
        p.b = d.wrBytes;
    }
}

}  // namespace yad
