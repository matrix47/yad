#include "yad/providers.hpp"
#include "yad/ha_values.hpp"
#include "yad/json_view.hpp"


#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace yad {

namespace {

// A key built from parts in a stack buffer: base() is the parts so far, k(suffix) the base with
// a suffix. An empty view when it does not fit.
class KeyBuf {
public:
    explicit KeyBuf(std::string_view a = {}, std::string_view b = {}, std::string_view c = {}, std::string_view d = {}) {
        append(a);
        append(b);
        append(c);
        append(d);
    }
    void append(std::string_view part) {
        if (!ok_ || n_ + part.size() > sizeof(buf_)) {
            ok_ = false;
            return;
        }
        part.copy(buf_ + n_, part.size());
        n_ += part.size();
    }
    std::string_view base() const { return ok_ ? std::string_view(buf_, n_) : std::string_view(); }
    std::string_view operator()(std::string_view suffix) {
        if (!ok_ || n_ + suffix.size() > sizeof(buf_)) return {};
        suffix.copy(buf_ + n_, suffix.size());
        return std::string_view(buf_, n_ + suffix.size());
    }

private:
    char buf_[160];  // host prefix + "disk." + a mountpoint (<= 95) + suffix
    size_t n_ = 0;
    bool ok_ = true;
};

// Snapshot::set, skipping a key that did not fit.
void put(Snapshot &out, std::string_view key, double v) {
    if (!key.empty()) out.set(key, v);
}
void put(Snapshot &out, std::string_view key, bool v) {
    if (!key.empty()) out.set(key, v);
}

}  // namespace

void writeDiskUsage(Snapshot &out, std::string_view pfx, double usedBytes, double totalBytes) {
    if (totalBytes <= 0.0 || pfx.empty()) return;  // empty: a name too long for a key
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    const double usedGb = std::max(0.0, usedBytes) / kGiB;
    const double totalGb = totalBytes / kGiB;
    KeyBuf key(pfx);
    put(out, key("used_pct"), std::clamp((100.0 * usedBytes) / totalBytes, 0.0, 100.0));
    put(out, key("used_gb"), usedGb);
    put(out, key("total_gb"), totalGb);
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
        KeyBuf key(pfx);
        put(out, key("rd_bps"), rd_);
        put(out, key("wr_bps"), wr_);
        put(out, key("max_bps"), max_);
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

NodeExporterScratch::NodeExporterScratch() {
    fs.reserve(6);
    mounts.reserve(12);
    disks.reserve(8);
    nets.reserve(6);
    chips.reserve(6);
    labels.reserve(8);
    temps.reserve(12);
    gpus.reserve(1);
    line.reserve(640);
}

size_t NodeExporterScratch::bytes() const {
    return sizeof(*this) + fs.capacity() * sizeof(Fs) + mounts.capacity() * sizeof(Mount) +
           disks.capacity() * sizeof(Disk) + nets.capacity() * sizeof(Net) + chips.capacity() * sizeof(HwmonChip) +
           labels.capacity() * sizeof(HwmonLabel) + temps.capacity() * sizeof(HwmonTemp) +
           gpus.capacity() * sizeof(Gpu) + line.capacity();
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
    line.clear();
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

// Sets `buf` to `v` when it fits whole (a cut name would make a wrong key).
template <size_t N>
void setIfFits(TextBuf<N> &buf, std::string_view v) {
    if (v.size() < N) buf = v;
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
    std::string &partial = cur_->line;
    std::string_view sv(data, len);

    // If a partial line was carried over from the previous TCP chunk, complete it first.
    if (!partial.empty()) {
        const size_t nl = sv.find('\n');
        if (nl == std::string_view::npos) {
            partial.append(data, len);
            return;
        }
        partial.append(data, nl);
        std::string_view completed(partial);
        if (!completed.empty() && completed.back() == '\r') completed.remove_suffix(1);
        processLine(completed);
        partial.clear();
        sv.remove_prefix(nl + 1);
    }

    // Zero-copy scan over complete lines directly inside `sv`!
    while (!sv.empty()) {
        const size_t nl = sv.find('\n');
        if (nl == std::string_view::npos) {
            partial.assign(sv.data(), sv.size());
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
        if (extractLabel(labels, "serial", serial) && !serial.empty()) setIfFits(d->serial, serial);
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
        if (d->serial.empty() && extractLabel(labels, "serial", serial) && !serial.empty()) setIfFits(d->serial, serial);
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
                if (m->dev.empty() && dev.substr(0, 5) == "/dev/") setIfFits(m->dev, dev.substr(5));
            }
        }
        if (mp == "/") {
            extractLabel(labels, "fstype", fstype);
            if (fstype != "rootfs" && fstype != "tmpfs") {
                if (rootDev_.empty() && dev.substr(0, 5) == "/dev/") setIfFits(rootDev_, dev.substr(5));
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
                if (e.chip == chip && e.sensor == sensor) l = &e;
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
        S::Net *ns = findOrAdd(t.nets, &S::Net::dev, dev);
        if (!ns) return;
        if (name == "node_network_up") { ns->up = (val > 0.5); ns->hasUp = true; }
        else if (name == "node_network_receive_bytes_total") { ns->rxBytes = val; ns->hasRx = true; }
        else { ns->txBytes = val; ns->hasTx = true; }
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

static bool isVirtualNetDevice(std::string_view d) {
    if (d == "ip") return true;  // IP-level pseudo interface, not a NIC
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
            if (n.hasRx) n.rxBps = counterRate(n.rxBytes, prev->a, dtSec);
            if (n.hasTx) n.txBps = counterRate(n.txBytes, prev->b, dtSec);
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
    KeyBuf k(pfx);
    put(out, k("_seq"), static_cast<double>(pollSeq_));
    if (sawCpu_) {
        put(out, k("cpu.total"), cpuPct);
        if (cpuTempC_ >= 0.0) put(out, k("cpu.temp"), cpuTempC_);
    }

    if (sawLoad_) {
        const int nCpu = std::max(1, cpuIdleCount_);
        const double load1 = std::max(0.0, load1_ - loadBaseline_);
        const double loadPct = std::clamp((100.0 * load1) / static_cast<double>(nCpu), 0.0, 100.0);
        put(out, k("load.1m"), load1);
        put(out, k("load.pct"), loadPct);
        const double freqHz = (maxCpuFreqHz_ >= 1e8) ? maxCpuFreqHz_ : fallbackCpuFreqHz_;
        if (freqHz >= 1e8) put(out, k("cpu.freq_hz"), freqHz);
    }

    if (sawMem_ && memTotalBytes_ > 0.0) {
        const double availBytes = memAvailBytes_ >= 0.0 ? memAvailBytes_ : memFreeCacheBytes_;
        const double usedBytes = std::max(0.0, memTotalBytes_ - availBytes);
        const double pct = (100.0 * usedBytes) / memTotalBytes_;
        const double usedGb = usedBytes / (1024.0 * 1024.0 * 1024.0);
        const double totalGb = memTotalBytes_ / (1024.0 * 1024.0 * 1024.0);
        put(out, k("mem.used_pct"), pct);
        put(out, k("mem.used_gb"), usedGb);
        put(out, k("mem.total_gb"), totalGb);

        if (swapTotalBytes_ > 0.0) {
            const double swapUsed = std::max(0.0, swapTotalBytes_ - swapFreeBytes_);
            const double swapPct = (100.0 * swapUsed) / swapTotalBytes_;
            const double sUsedGb = swapUsed / (1024.0 * 1024.0 * 1024.0);
            const double sTotalGb = swapTotalBytes_ / (1024.0 * 1024.0 * 1024.0);
            put(out, k("swap.used_pct"), swapPct);
            put(out, k("swap.used_gb"), sUsedGb);
            put(out, k("swap.total_gb"), sTotalGb);
        } else {
            put(out, k("swap.used_pct"), 0.0);
            put(out, k("swap.total_gb"), 0.0);  // the detail line shows "0G"
        }
    }

    if (sawFsRootSize_ && sawFsRootAvail_ && fsRootSizeBytes_ > 0.0) {
        writeDiskUsage(out, KeyBuf(pfx, "disk.").base(), fsRootSizeBytes_ - fsRootAvailBytes_, fsRootSizeBytes_);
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
        writeDiskUsage(out, KeyBuf(pfx, "disk.", disk, ".").base(), used, total);
        const S::Disk *d = findEntry(t.disks, &S::Disk::dev, disk);
        if (d && !d->serial.empty()) writeDiskUsage(out, KeyBuf(pfx, "disk.", d->serial.view(), ".").base(), used, total);
    }

    for (const auto &m : t.mounts) {
        if (m.sizeBytes > 0.0 && m.availBytes >= 0.0) {
            writeDiskUsage(out, KeyBuf(pfx, "disk.", m.path.view(), ".").base(), m.sizeBytes - m.availBytes, m.sizeBytes);
        }
    }

    // Drive power state, disk.<kernel name|serial>.spinning, and throughput,
    // disk.<kernel name|serial>.{rd_bps,wr_bps,max_bps}
    for (const auto &d : t.disks) {
        for (std::string_view name : {d.dev.view(), d.serial.view()}) {
            if (name.empty()) continue;
            KeyBuf dk(pfx, "disk.", name, ".");
            if (d.hasSpunDown) put(out, dk("spinning"), !d.spunDown);
            if (d.hasIo) {
                put(out, dk("rd_bps"), d.rdBps);
                put(out, dk("wr_bps"), d.wrBps);
                put(out, dk("max_bps"), d.maxBps);
            }
        }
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
                for (const auto &d : t.disks) {
                    if (!d.serial.empty() && d.serial == item) disk = d.dev.view();
                }
                for (const auto &fs : t.fs) {
                    if (usable(fs) && diskOfPartition(fs.dev.view()) == disk) {
                        tot.addFs(fs.dev.view(), fs.sizeBytes - fs.freeBytes, fs.sizeBytes);
                    }
                }
                addDiskIo(disk);
            }
        }
        tot.write(out, KeyBuf(pfx, "disk.", sum.name, ".").base());
    }

    if (sawVoltAlarm_) {
        put(out, k("health.volt_ok"), !voltAlarm_);
    }
    if (sawBtrfs_) {
        put(out, k("health.btrfs_ok"), btrfsErrors_ < 0.5);
    }
    if (sawSystemdFailed_) {
        put(out, k("health.systemd_ok"), systemdFailed_ < 0.5);
    }
    if (sawMd_) {
        // OK = no array degraded and no failed member; the health.md detail line shows "5/5".
        put(out, k("health.md_ok"), mdDegraded_ < 0.5 && mdFailed_ < 0.5);
        put(out, k("health.md_active"), mdActive_);
        put(out, k("health.md_required"), mdRequired_);
    }
    if (bootTimeSec_ > 0.0 && scrapeTimeSec_ > bootTimeSec_) {
        const long up = static_cast<long>(scrapeTimeSec_ - bootTimeSec_);
        put(out, k("sys.uptime_s"), static_cast<double>(up));  // the "sys.uptime" detail line
    }
    if (driveTempMaxC_ >= 0.0) put(out, k("drives.temp_max"), driveTempMaxC_);

    double allNetRxBps = 0.0, allNetTxBps = 0.0;
    bool allNetUp = false, sawPhysNet = false;
    for (const auto &n : t.nets) {
        KeyBuf np(pfx, "net.", n.dev.view(), ".");
        const bool isUp = n.hasUp ? n.up : true;
        put(out, np("up"), isUp);
        put(out, np("rx_bps"), n.rxBps);
        put(out, np("tx_bps"), n.txBps);
        if (!isVirtualNetDevice(n.dev.view())) {
            sawPhysNet = true;
            allNetUp = allNetUp || isUp;
            allNetRxBps += n.rxBps;
            allNetTxBps += n.txBps;
        }
        if (n.dev == autoNetDev_.view()) {
            // "auto" alias: the host's main physical interface, for cards that don't know its name.
            KeyBuf ap(pfx, "net.auto.");
            put(out, ap("up"), isUp);
            put(out, ap("rx_bps"), n.rxBps);
            put(out, ap("tx_bps"), n.txBps);
        }
    }
    if (sawPhysNet) {
        KeyBuf ap(pfx, "net.all.");
        put(out, ap("up"), allNetUp);
        put(out, ap("rx_bps"), allNetRxBps);
        put(out, ap("tx_bps"), allNetTxBps);
    }

    if (!t.gpus.empty()) {
        for (const auto &g : t.gpus) {
            KeyBuf gp(pfx, "gpu.", g.idx.view(), ".");
            double memPct = -1.0;
            put(out, gp("suspended"), g.suspended != 0);
            if (g.utilPct >= 0.0) {
                put(out, gp("util"), g.utilPct);
                if (g.tempC >= 0.0) put(out, gp("temp"), g.tempC);
            }
            if (g.memUsedBytes >= 0.0 && g.memTotalBytes > 0.0) {
                const double pct = (100.0 * g.memUsedBytes) / g.memTotalBytes;
                const double usedGb = g.memUsedBytes / (1024.0 * 1024.0 * 1024.0);
                const double totalGb = g.memTotalBytes / (1024.0 * 1024.0 * 1024.0);
                memPct = pct;
                put(out, gp("mem_pct"), pct);
                put(out, gp("mem_used_gb"), usedGb);
                put(out, gp("mem_total_gb"), totalGb);
            }
            if (g.powerW >= 0.0) {
                put(out, gp("power_w"), g.powerW);
                if (g.powerLimitW > 0.0) {
                    put(out, gp("power_limit_w"), g.powerLimitW);
                    put(out, gp("power_pct"), (100.0 * g.powerW) / g.powerLimitW);
                }
            }
            if (g.memUtilPct >= 0.0) put(out, gp("mem_util"), g.memUtilPct);
            if (g.encPct >= 0.0) put(out, gp("enc_pct"), g.encPct);
            if (g.decPct >= 0.0) put(out, gp("dec_pct"), g.decPct);
            if (g.fanPct >= 0.0) put(out, gp("fan_pct"), g.fanPct);

            if (g.idx == "0") {
                if (g.utilPct >= 0.0) put(out, k("gpu.util"), g.utilPct);
                if (g.tempC >= 0.0) put(out, k("gpu.temp"), g.tempC);
                if (g.memUsedBytes >= 0.0 && g.memTotalBytes > 0.0) {
                    put(out, k("gpu.mem_pct"), memPct);
                    put(out, k("gpu.mem_used_gb"), g.memUsedBytes / (1024.0 * 1024.0 * 1024.0));
                    put(out, k("gpu.mem_total_gb"), g.memTotalBytes / (1024.0 * 1024.0 * 1024.0));
                }
                if (g.powerW >= 0.0) {
                    put(out, k("gpu.power_w"), g.powerW);
                    if (g.powerLimitW > 0.0) put(out, k("gpu.power_limit_w"), g.powerLimitW);
                }
            }
        }
    } else {
        if (gpuUtilPct_ >= 0.0) put(out, k("gpu.util"), gpuUtilPct_);
        if (gpuTempC_ >= 0.0) put(out, k("gpu.temp"), gpuTempC_);

        if (gpuMemUsedBytes_ >= 0.0 && (gpuMemTotalBytes_ > 0.0 || gpuMemFreeBytes_ >= 0.0)) {
            const double total = (gpuMemTotalBytes_ > 0.0) ? gpuMemTotalBytes_ : (gpuMemUsedBytes_ + gpuMemFreeBytes_);
            if (total > 0.0) {
                const double pct = (100.0 * gpuMemUsedBytes_) / total;
                const double usedGb = gpuMemUsedBytes_ / (1024.0 * 1024.0 * 1024.0);
                const double totalGb = total / (1024.0 * 1024.0 * 1024.0);
                put(out, k("gpu.mem_pct"), pct);
                put(out, k("gpu.mem_used_gb"), usedGb);
                put(out, k("gpu.mem_total_gb"), totalGb);
            }
        }
    }
}

void NodeExporterParser::pickAutoNetDevice() {
    // Keep the current choice while it exists and is up, so the card doesn't hop between NICs.
    const auto &nets = tables().nets;
    for (const auto &n : nets) {
        if (n.dev == autoNetDev_.view() && (!n.hasUp || n.up)) return;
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
    std::string &partial = cur_->line;
    if (!partial.empty()) {
        if (partial.back() == '\r') partial.pop_back();
        processLine(partial);
        partial.clear();
    }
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
        std::string_view resolved = ht.chip.view();
        for (const auto &c : t.chips) {
            if (c.chip == ht.chip.view()) {
                resolved = c.name.view();
                break;
            }
        }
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
        p.a = n.rxBytes;
        p.b = n.txBytes;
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

// ---------------- HaProtocol ----------------

void HaProtocol::configure(const std::string &token, const std::vector<std::string> &watchedEntities) {
    token_ = token;
    watched_.clear();
    for (const auto &e : watchedEntities) {
        if (!e.empty()) watched_.push_back(e);
    }
    std::sort(watched_.begin(), watched_.end());
    watched_.erase(std::unique(watched_.begin(), watched_.end()), watched_.end());
    // The biggest reply: auth (the token) or subscribe_entities (every entity id), each
    // character escaped at worst.
    size_t ids = 0;
    for (const auto &e : watched_) ids += 6 * e.size() + 3;
    out_.clear();
    out_.reserve(128 + std::max(6 * token_.size(), ids));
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

bool HaProtocol::isWatched(std::string_view entityId) const {
    if (watched_.empty()) return true;
    auto it = std::lower_bound(watched_.begin(), watched_.end(), entityId,
                               [](const std::string &a, std::string_view b) { return std::string_view(a) < b; });
    return it != watched_.end() && std::string_view(*it) == entityId;
}

// A state as a number or bool; text ("unavailable", "home", "sunny") is an empty value.
static SnapshotValue haStateValue(std::string_view t) {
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

namespace {

// "ha.<entity>" and "ha.<entity>.<name>" in a stack buffer; an empty view when too long.
class HaKey {
public:
    explicit HaKey(std::string_view entityId) {
        ok_ = 3 + entityId.size() + 1 < sizeof(buf_);
        if (!ok_) return;
        std::memcpy(buf_, "ha.", 3);
        entityId.copy(buf_ + 3, entityId.size());
        base_ = 3 + entityId.size();
    }
    std::string_view base() const { return ok_ ? std::string_view(buf_, base_) : std::string_view(); }
    std::string_view with(std::string_view name) {
        if (!ok_ || base_ + 1 + name.size() > sizeof(buf_)) return {};
        buf_[base_] = '.';
        name.copy(buf_ + base_ + 1, name.size());
        return std::string_view(buf_, base_ + 1 + name.size());
    }

private:
    char buf_[256];
    size_t base_ = 0;
    bool ok_ = false;
};

}  // namespace

static bool applyHaStateAndAttrs(std::string_view entityId,
                                 const json::Value &st,
                                 const json::Value &attrs,
                                 Snapshot &states) {
    HaKey key(entityId);
    if (key.base().empty()) return false;
    bool changed = false;
    if (st.isString()) {
        char text[64];
        const std::string_view t = st.text(text);
        changed |= states.setIfChanged(key.base(), haStateValue(t));
        const WeatherCondition cond = weatherConditionFromText(t);
        const std::string_view condKey = key.with("condition");
        if (cond != WeatherCondition::None) {
            changed |= states.setIfChanged(condKey, SnapshotValue::fromDouble(static_cast<double>(cond)));
        } else if (states.contains(condKey)) {
            states.erase(condKey);
            changed = true;
        }
    } else if (st.isNumber()) {
        changed |= states.setIfChanged(key.base(), SnapshotValue::fromDouble(st.number()));
    } else if (st.isBool()) {
        changed |= states.setIfChanged(key.base(), SnapshotValue::fromBool(st.isTrue()));
    }

    attrs.forEachMember([&](const json::Value &k, const json::Value &a) {
        char name[96];
        const std::string_view attrName = k.text(name);
        if (a.isString()) {
            if (!isHaUnitAttribute(attrName)) return;  // friendly_name, icon, attribution, ...
            char unitText[32];
            const int unit = haUnitCode(a.text(unitText));
            if (unit == 0) return;
            changed |= states.setIfChanged(key.with(attrName), SnapshotValue::fromDouble(unit));
        } else if (a.isNumber()) {
            changed |= states.setIfChanged(key.with(attrName), SnapshotValue::fromDouble(a.number()));
        } else if (a.isBool()) {
            changed |= states.setIfChanged(key.with(attrName), SnapshotValue::fromBool(a.isTrue()));
        }
    });
    return changed;
}

void HaProtocol::sendGetStatesAndSubscribe(FunctionRef<void(std::string_view)> send) {
    char msg[96];
    getStatesId_ = nextId_++;
    send(std::string_view(msg, static_cast<size_t>(std::snprintf(msg, sizeof(msg),
                                                                   R"({"id":%d,"type":"get_states"})", getStatesId_))));
    const int subId = nextId_++;
    send(std::string_view(msg, static_cast<size_t>(std::snprintf(
                                   msg, sizeof(msg), R"({"id":%d,"type":"subscribe_events","event_type":"state_changed"})",
                                   subId))));
}

bool HaProtocol::onTextMessage(std::string_view msg, FunctionRef<void(std::string_view)> send) {
    const json::Value obj = json::parse(msg);
    if (!obj.isObject()) return false;
    const json::Value type = obj.get("type");

    // A state object of get_states or a state_changed event (the legacy API).
    auto applyEntity = [&](const json::Value &stateObj) {
        if (!stateObj.isObject()) return false;
        char id[160];
        const json::Value ent = stateObj.get("entity_id");
        if (!ent.isString()) return false;
        const std::string_view entityId = ent.text(id);
        if (!isWatched(entityId)) return false;
        return applyHaStateAndAttrs(entityId, stateObj.get("state"), stateObj.get("attributes"), states_);
    };

    if (type.equals("auth_required")) {
        out_.assign(R"({"type":"auth","access_token":)");
        json::appendString(out_, token_);
        out_.push_back('}');
        send(out_);
        return false;
    }

    if (type.equals("auth_ok")) {
        authenticated_ = true;
        connected_ = true;
        getStatesId_ = -1;
        subEntitiesId_ = -1;

        if (!watched_.empty()) {
            // Use subscribe_entities filtered strictly to watched_ (~1-2 KB initial snapshot
            // instead of a 500 KB - 2 MB full get_states dump + house-wide event firehose).
            subEntitiesId_ = nextId_++;
            char head[64];
            std::snprintf(head, sizeof(head), R"({"id":%d,"type":"subscribe_entities","entity_ids":[)", subEntitiesId_);
            out_.assign(head);
            for (size_t i = 0; i < watched_.size(); ++i) {
                if (i > 0) out_.push_back(',');
                json::appendString(out_, watched_[i]);
            }
            out_.append("]}");
            send(out_);
        } else {
            sendGetStatesAndSubscribe(send);
        }
        return true;
    }

    if (type.equals("auth_invalid")) {
        authFailed_ = true;
        connected_ = false;
        char text[96];
        const json::Value m = obj.get("message");
        lastError_ = m.isString() ? m.text(text) : std::string_view("Authentication invalid");
        return false;
    }

    if (type.equals("result")) {
        const json::Value idItem = obj.get("id");
        const bool ok = obj.get("success").isTrue();
        const int respId = idItem.isNumber() ? static_cast<int>(idItem.number()) : -1;
        if (respId == subEntitiesId_ && !ok) {
            // Fallback for very old Home Assistant (< 2022.4) without subscribe_entities
            subEntitiesId_ = -1;
            sendGetStatesAndSubscribe(send);
            return false;
        }
        if (respId == getStatesId_ && ok) {
            bool changed = false;
            obj.get("result").forEachItem([&](const json::Value &st) { changed |= applyEntity(st); });
            return changed;
        }
        return false;
    }

    if (type.equals("event")) {
        const json::Value idItem = obj.get("id");
        const int evId = idItem.isNumber() ? static_cast<int>(idItem.number()) : -1;
        const json::Value ev = obj.get("event");

        // Compact subscribe_entities payload ("a" = added initial states, "c" = delta changes)
        if (ev.isObject() && (evId == subEntitiesId_ || !ev.get("event_type").valid())) {
            bool changed = false;
            char id[160];
            ev.get("a").forEachMember([&](const json::Value &k, const json::Value &ent) {
                if (!ent.isObject()) return;
                const std::string_view entityId = k.text(id);
                if (!isWatched(entityId)) return;
                changed |= applyHaStateAndAttrs(entityId, ent.get("s"), ent.get("a"), states_);
            });
            ev.get("c").forEachMember([&](const json::Value &k, const json::Value &ent) {
                if (!ent.isObject()) return;
                const std::string_view entityId = k.text(id);
                if (!isWatched(entityId)) return;
                const json::Value plus = ent.get("+");
                const json::Value &src = plus.isObject() ? plus : ent;
                changed |= applyHaStateAndAttrs(entityId, src.get("s"), src.get("a"), states_);
            });
            return changed;
        }

        if (ev.isObject() && ev.get("event_type").equals("state_changed")) {
            const json::Value newState = ev.get("data").get("new_state");
            if (newState.isObject()) return applyEntity(newState);
        }
    }

    return false;
}

void HaProtocol::mergeIntoSnapshot(Snapshot &out) const {
    out.set("ha._connected", connected_);  // e.g. a sensor_dot showing the link
    out.mergeFrom(states_);
}

}  // namespace yad
