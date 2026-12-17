#include "yad/posix_platform.hpp"
#include "yad/providers.hpp"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

// Sampling allocates nothing: files are read into stack buffers, directories listed with
// getdents64 (opendir allocates a DIR), and per-interface / per-disk state lives in fixed tables.

namespace yad {

namespace {

// printf into buf; returns buf.
template <size_t N>
const char *fmtPath(char (&buf)[N], const char *fmt, ...) __attribute__((format(printf, 2, 3)));
template <size_t N>
const char *fmtPath(char (&buf)[N], const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, N, fmt, ap);
    va_end(ap);
    return buf;
}

// The first line of a (sysfs / procfs) file into buf, trailing whitespace cut; "" when it cannot
// be read. Returns buf.
const char *readFirstLine(const char *path, char *buf, size_t n) {
    buf[0] = '\0';
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return buf;
    const ssize_t got = ::read(fd, buf, n - 1);
    ::close(fd);
    if (got <= 0) return buf;
    size_t len = static_cast<size_t>(got);
    if (const void *nl = std::memchr(buf, '\n', len)) len = static_cast<size_t>(static_cast<const char *>(nl) - buf);
    while (len > 0 && (buf[len - 1] == '\r' || buf[len - 1] == ' ')) --len;
    buf[len] = '\0';
    return buf;
}

template <size_t N>
const char *readFirstLine(const char *path, char (&buf)[N]) {
    return readFirstLine(path, buf, N);
}

// The lines of a file, through a fixed buffer (a longer line is skipped).
class LineReader {
public:
    explicit LineReader(const char *path) : fd_(::open(path, O_RDONLY | O_CLOEXEC)) {}
    ~LineReader() {
        if (fd_ >= 0) ::close(fd_);
    }
    LineReader(const LineReader &) = delete;
    LineReader &operator=(const LineReader &) = delete;

    bool ok() const { return fd_ >= 0; }

    bool next(std::string_view &line) {
        while (fd_ >= 0) {
            if (const void *nl = std::memchr(buf_ + pos_, '\n', len_ - pos_)) {
                const size_t end = static_cast<size_t>(static_cast<const char *>(nl) - buf_);
                const bool skip = skipping_;
                skipping_ = false;
                line = std::string_view(buf_ + pos_, end - pos_);
                pos_ = end + 1;
                if (!skip) return true;
                continue;
            }
            // Keep the partial line, read more behind it.
            if (pos_ > 0) {
                std::memmove(buf_, buf_ + pos_, len_ - pos_);
                len_ -= pos_;
                pos_ = 0;
            }
            if (len_ == sizeof(buf_)) {  // a line longer than the buffer: drop it up to its end
                len_ = 0;
                skipping_ = true;
            }
            const ssize_t got = ::read(fd_, buf_ + len_, sizeof(buf_) - len_);
            if (got <= 0) {
                if (len_ > 0 && !skipping_) {  // the last line, without a newline
                    line = std::string_view(buf_, len_);
                    len_ = 0;
                    return true;
                }
                return false;
            }
            len_ += static_cast<size_t>(got);
        }
        return false;
    }

private:
    int fd_;
    char buf_[4096];
    size_t pos_ = 0, len_ = 0;
    bool skipping_ = false;
};

struct Dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[1];
};

// fn(name) for each entry of a directory but "." and ".."; stops when fn returns false.
template <typename Fn>
void forEachDirEntry(const char *path, Fn &&fn) {
    const int fd = ::open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    alignas(8) char buf[4096];
    while (true) {
        const long n = ::syscall(SYS_getdents64, fd, buf, sizeof(buf));
        if (n <= 0) break;
        for (long off = 0; off < n;) {
            const auto *d = reinterpret_cast<const Dirent64 *>(buf + off);
            off += d->d_reclen;
            const char *name = d->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;
            if (!fn(name)) {
                ::close(fd);
                return;
            }
        }
    }
    ::close(fd);
}

// A snapshot key: a prefix ("net.eth0.") set once, then a name per value.
class KeyBuf {
public:
    KeyBuf &prefix(std::string_view a, std::string_view b = {}, std::string_view c = {}) {
        base_ = 0;
        ok_ = true;
        for (std::string_view part : {a, b, c}) {
            if (base_ + part.size() > sizeof(buf_) - 16) {
                ok_ = false;
                break;
            }
            part.copy(buf_ + base_, part.size());
            base_ += part.size();
        }
        return *this;
    }
    std::string_view view() const { return ok_ ? std::string_view(buf_, base_) : std::string_view(); }
    std::string_view operator()(const char *name) {
        if (!ok_) return {};
        const size_t n = std::strlen(name);
        std::memcpy(buf_ + base_, name, n);
        return std::string_view(buf_, base_ + n);
    }

private:
    char buf_[256];
    size_t base_ = 0;
    bool ok_ = true;
};

template <size_t N>
bool copyName(char (&dst)[N], std::string_view src) {
    if (src.size() >= N) return false;
    src.copy(dst, src.size());
    dst[src.size()] = '\0';
    return true;
}

std::string findCpuTempPath() {
    static const char *kPreferred[] = {"coretemp", "k10temp", "zenpower", "acpitz"};
    std::vector<std::string> entries;
    forEachDirEntry("/sys/class/hwmon", [&](const char *name) {
        if (std::strncmp(name, "hwmon", 5) == 0) entries.emplace_back(name);
        return true;
    });
    for (const char *pref : kPreferred) {
        for (const auto &entry : entries) {
            char path[PATH_MAX], line[64];
            if (std::strcmp(readFirstLine(fmtPath(path, "/sys/class/hwmon/%s/name", entry.c_str()), line), pref) == 0) {
                fmtPath(path, "/sys/class/hwmon/%s/temp1_input", entry.c_str());
                if (::access(path, R_OK) == 0) return path;
            }
        }
    }
    return {};
}

struct NvmlUtilization {
    unsigned int gpu;
    unsigned int memory;
};

struct NvmlMemory {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
};

constexpr int kMaxNet = 64;
constexpr int kMaxDisks = 32;
constexpr int kMaxFs = 64;
constexpr int kMaxMounts = 64;

class LinuxLocalSysProvider : public ILocalSysProvider {
public:
    LinuxLocalSysProvider() {
        cpuTempPath_ = findCpuTempPath();
        lastNetTime_ = std::chrono::steady_clock::now();
        Snapshot warmup;
        sample(warmup);
    }

    ~LinuxLocalSysProvider() override {
        if (nvmlReady_ && fnShutdown_) fnShutdown_();
        if (nvmlHandle_) ::dlclose(nvmlHandle_);
    }

    void sample(Snapshot &out) override {
        const auto now = std::chrono::steady_clock::now();
        const double dtSec = std::max(0.05, std::chrono::duration<double>(now - lastNetTime_).count());
        lastNetTime_ = now;

        sampleCpu(out);
        sampleLoad(out);
        sampleMemory(out);
        sampleGpu(out);
        sampleNetwork(out, dtSec);
        sampleDisks(out);
        sampleDiskIo(out, dtSec);
        writeDiskSums(out);
    }

    void setDiskSums(const std::vector<DiskSum> &sums) override { diskSums_ = sums; }

private:
    void initNvml() {
        nvmlAttempted_ = true;
        nvmlHandle_ = ::dlopen("libnvidia-ml.so.1", RTLD_LAZY);
        if (!nvmlHandle_) nvmlHandle_ = ::dlopen("libnvidia-ml.so", RTLD_LAZY);
        if (!nvmlHandle_) return;

        fnInit_ = reinterpret_cast<int (*)()>(::dlsym(nvmlHandle_, "nvmlInit_v2"));
        fnShutdown_ = reinterpret_cast<int (*)()>(::dlsym(nvmlHandle_, "nvmlShutdown"));
        fnGetHandle_ = reinterpret_cast<int (*)(unsigned int, void **)>(::dlsym(nvmlHandle_, "nvmlDeviceGetHandleByIndex_v2"));
        fnGetUtil_ = reinterpret_cast<int (*)(void *, void *)>(::dlsym(nvmlHandle_, "nvmlDeviceGetUtilizationRates"));
        fnGetMem_ = reinterpret_cast<int (*)(void *, void *)>(::dlsym(nvmlHandle_, "nvmlDeviceGetMemoryInfo"));
        fnGetTemp_ = reinterpret_cast<int (*)(void *, int, unsigned int *)>(::dlsym(nvmlHandle_, "nvmlDeviceGetTemperature"));

        if (fnInit_ && fnGetHandle_ && fnGetUtil_ && fnInit_() == 0) {
            if (fnGetHandle_(0, &nvmlDev_) == 0 && nvmlDev_ != nullptr) nvmlReady_ = true;
        }
    }

    void sampleCpu(Snapshot &out) {
        char line[512];
        readFirstLine("/proc/stat", line);
        double cpuPct = 0.0;
        if (std::strncmp(line, "cpu ", 4) == 0) {
            uint64_t cols[16];
            int n = 0;
            const char *p = line + 4;
            while (n < 16) {
                char *end = nullptr;
                const uint64_t v = std::strtoull(p, &end, 10);
                if (end == p) break;
                cols[n++] = v;
                p = end;
            }
            if (n >= 4) {
                uint64_t total = 0;
                for (int i = 0; i < n; ++i) total += cols[i];
                const uint64_t idle = cols[3] + (n > 4 ? cols[4] : 0);
                const uint64_t active = total - idle;
                if (hasPrevCpu_ && total > prevCpuTotal_) {
                    cpuPct = std::clamp((100.0 * (active - prevCpuActive_)) / double(total - prevCpuTotal_), 0.0, 100.0);
                }
                prevCpuActive_ = active;
                prevCpuTotal_ = total;
                hasPrevCpu_ = true;
            }
        }

        out.set("cpu.total", cpuPct);
        if (!cpuTempPath_.empty()) {
            char ts[32];
            readFirstLine(cpuTempPath_.c_str(), ts);
            char *end = nullptr;
            const double milliC = std::strtod(ts, &end);
            if (end && end != ts && milliC > 0) out.set("cpu.temp", milliC / 1000.0);
        }
    }

    // Same keys as the node_exporter provider: load.1m, load.pct (1-minute load per online CPU)
    // and cpu.freq_hz (the fastest core's current clock when cpufreq reports one), which the
    // load.detail line shows ("0.59 4.2G").
    void sampleLoad(Snapshot &out) {
        char line[128];
        readFirstLine("/proc/loadavg", line);
        char *end = nullptr;
        const double load1 = std::strtod(line, &end);
        if (!end || end == line) return;
        const long nCpu = std::max(1L, ::sysconf(_SC_NPROCESSORS_ONLN));
        out.set("load.1m", load1);
        out.set("load.pct", std::clamp((100.0 * load1) / static_cast<double>(nCpu), 0.0, 100.0));

        if (cpuFreqPaths_.empty() && !cpuFreqScanned_) {  // once, from the constructor's warm-up
            cpuFreqScanned_ = true;
            forEachDirEntry("/sys/devices/system/cpu", [&](const char *name) {
                if (std::strncmp(name, "cpu", 3) != 0 || name[3] < '0' || name[3] > '9') return true;
                char path[PATH_MAX];
                fmtPath(path, "/sys/devices/system/cpu/%s/cpufreq/scaling_cur_freq", name);
                if (::access(path, R_OK) == 0) cpuFreqPaths_.emplace_back(path);
                return true;
            });
        }
        double maxKHz = 0.0;
        for (const auto &path : cpuFreqPaths_) {
            char khz[32];
            maxKHz = std::max(maxKHz, std::strtod(readFirstLine(path.c_str(), khz), nullptr));
        }
        if (maxKHz >= 1e5) out.set("cpu.freq_hz", maxKHz * 1e3);
    }

    void sampleMemory(Snapshot &out) {
        LineReader lines("/proc/meminfo");
        if (!lines.ok()) return;
        uint64_t memTotalKb = 0, memAvailKb = 0, swapTotalKb = 0, swapFreeKb = 0;
        std::string_view line;
        while (lines.next(line)) {
            const size_t colon = line.find(':');
            if (colon == std::string_view::npos) continue;
            const std::string_view key = line.substr(0, colon);
            char num[32];
            const std::string_view rest = line.substr(colon + 1);
            const size_t n = std::min(rest.size(), sizeof(num) - 1);
            rest.copy(num, n);
            num[n] = '\0';
            char *end = nullptr;
            const uint64_t val = std::strtoull(num, &end, 10);
            if (end == num) continue;
            if (key == "MemTotal") memTotalKb = val;
            else if (key == "MemAvailable") memAvailKb = val;
            else if (key == "SwapTotal") swapTotalKb = val;
            else if (key == "SwapFree") swapFreeKb = val;
        }
        if (memTotalKb > 0) {
            const uint64_t usedKb = memTotalKb > memAvailKb ? (memTotalKb - memAvailKb) : 0;
            const double pct = (100.0 * usedKb) / double(memTotalKb);
            const double usedGb = usedKb / (1024.0 * 1024.0);
            const double totalGb = memTotalKb / (1024.0 * 1024.0);
            out.set("mem.used_pct", pct);
            out.set("mem.used_gb", usedGb);
            out.set("mem.total_gb", totalGb);
        }
        if (swapTotalKb > 0) {
            const uint64_t usedKb = swapTotalKb > swapFreeKb ? (swapTotalKb - swapFreeKb) : 0;
            const double pct = (100.0 * usedKb) / double(swapTotalKb);
            const double usedGb = usedKb / (1024.0 * 1024.0);
            const double totalGb = swapTotalKb / (1024.0 * 1024.0);
            out.set("swap.used_pct", pct);
            out.set("swap.used_gb", usedGb);
            out.set("swap.total_gb", totalGb);
        } else {
            out.set("swap.used_pct", 0.0);
            out.set("swap.total_gb", 0.0);  // the detail line shows "0G"
        }
    }

    void sampleGpu(Snapshot &out) {
        if (!nvmlAttempted_) initNvml();
        if (nvmlReady_) {
            out.set("gpu.present", true);
            NvmlUtilization util{0, 0};
            if (fnGetUtil_(nvmlDev_, &util) == 0) out.set("gpu.util", double(util.gpu));
            if (fnGetTemp_) {
                unsigned int t = 0;
                if (fnGetTemp_(nvmlDev_, 0, &t) == 0) out.set("gpu.temp", double(t));
            }
            if (fnGetMem_) {
                NvmlMemory mem{0, 0, 0};
                if (fnGetMem_(nvmlDev_, &mem) == 0 && mem.total > 0) {
                    const double pct = (100.0 * mem.used) / double(mem.total);
                    const double usedGb = mem.used / (1024.0 * 1024.0 * 1024.0);
                    const double totalGb = mem.total / (1024.0 * 1024.0 * 1024.0);
                    out.set("gpu.mem_pct", pct);
                    out.set("gpu.mem_used_gb", usedGb);
                    out.set("gpu.mem_total_gb", totalGb);
                }
            }
            return;
        }

        bool found = false;
        forEachDirEntry("/sys/class/drm", [&](const char *name) {
            if (std::strncmp(name, "card", 4) != 0 || std::strchr(name, '-')) return true;
            char path[PATH_MAX], busyStr[32];
            readFirstLine(fmtPath(path, "/sys/class/drm/%s/device/gpu_busy_percent", name), busyStr);
            if (busyStr[0] == '\0') return true;
            out.set("gpu.present", true);
            out.set("gpu.util", std::strtod(busyStr, nullptr));

            char uStr[32], tStr[32];
            readFirstLine(fmtPath(path, "/sys/class/drm/%s/device/mem_info_vram_used", name), uStr);
            readFirstLine(fmtPath(path, "/sys/class/drm/%s/device/mem_info_vram_total", name), tStr);
            if (uStr[0] != '\0' && tStr[0] != '\0') {
                const uint64_t vu = std::strtoull(uStr, nullptr, 10);
                const uint64_t vt = std::strtoull(tStr, nullptr, 10);
                if (vt > 0) {
                    out.set("gpu.mem_pct", (100.0 * vu) / double(vt));
                    out.set("gpu.mem_used_gb", vu / (1024.0 * 1024.0 * 1024.0));
                    out.set("gpu.mem_total_gb", vt / (1024.0 * 1024.0 * 1024.0));
                }
            }
            found = true;
            return false;
        });
        if (found) return;

        out.set("gpu.util", 0.0);
        out.set("gpu.present", false);  // the detail lines show "N/A"
        out.set("gpu.mem_pct", 0.0);
    }

    // ---- Disks ------------------------------------------------------------------------------

    // A whole disk: from /sys/block (with throughput), or only named by a mounted filesystem.
    struct Disk {
        char name[32] = {};
        char serial[64] = {};  // udev ID_SERIAL_SHORT, as node_exporter reports node_disk_info{serial=...}
        bool block = false;    // listed in /sys/block: its throughput is sampled
        bool rotational = false;
        uint64_t rd = 0, wr = 0;  // byte counters of the last sample
        bool hasPrev = false;
        bool hasIo = false;  // rates below are this sample's
        double rdBps = 0.0, wrBps = 0.0, maxBps = 0.0;
        double used = 0.0, total = 0.0;  // its filesystems, summed
        bool hasUsage = false;
    };
    struct Fs {
        char dev[32] = {};  // sdc2, dm-0
        double used = 0.0, total = 0.0;
        int disk = -1;
    };
    struct Mount {
        char mp[192] = {};
        int fs = -1;
        double used = 0.0, total = 0.0;  // this mount's statvfs
    };

    int findDisk(std::string_view name) const {
        for (int i = 0; i < diskCount_; ++i) {
            if (name == disks_[i].name) return i;
        }
        return -1;
    }

    // Map a block device name (partition or whole disk) to its whole-disk name, into out.
    static void parentDiskOf(const char *dev, char (&out)[32]) {
        copyName(out, dev);
        char path[PATH_MAX];
        struct stat sb {};
        if (::stat(fmtPath(path, "/sys/class/block/%s/partition", dev), &sb) != 0) return;  // already a disk
        char resolved[PATH_MAX];
        if (!::realpath(fmtPath(path, "/sys/class/block/%s", dev), resolved)) return;
        std::string_view p(resolved);
        p = p.substr(0, p.find_last_of('/'));
        copyName(out, p.substr(p.find_last_of('/') + 1));
    }

    // udev's ID_SERIAL_SHORT for a disk, into out ("" when unknown).
    static void udevSerialOf(const char *disk, char (&out)[64]) {
        out[0] = '\0';
        char path[PATH_MAX], mm[32];
        readFirstLine(fmtPath(path, "/sys/class/block/%s/dev", disk), mm);
        if (mm[0] == '\0') return;
        LineReader lines(fmtPath(path, "/run/udev/data/b%s", mm));
        std::string_view line;
        constexpr std::string_view kKey = "E:ID_SERIAL_SHORT=";
        while (lines.next(line)) {
            if (line.substr(0, kKey.size()) == kKey) {
                copyName(out, line.substr(kKey.size()));
                return;
            }
        }
    }

    // Whole disks under /sys/block with their udev serial and rotational flag, keeping each one's
    // last byte counters. Refreshed with the slow disk-usage pass so hotplugged disks show up
    // within a few seconds.
    void refreshDisks() {
        Disk *old = prevDisks_;
        std::copy(disks_, disks_ + diskCount_, old);
        const int oldCount = diskCount_;
        diskCount_ = 0;
        forEachDirEntry("/sys/block", [&](const char *dev) {
            if (std::strncmp(dev, "loop", 4) == 0 || std::strncmp(dev, "ram", 3) == 0 ||
                std::strncmp(dev, "zram", 4) == 0 || std::strncmp(dev, "sr", 2) == 0) {
                return true;
            }
            if (diskCount_ == kMaxDisks) return false;
            Disk d;
            if (!copyName(d.name, dev)) return true;
            for (int i = 0; i < oldCount; ++i) {
                if (std::strcmp(old[i].name, dev) == 0 && old[i].block) {
                    d.rd = old[i].rd;
                    d.wr = old[i].wr;
                    d.hasPrev = old[i].hasPrev;
                    break;
                }
            }
            d.block = true;
            udevSerialOf(dev, d.serial);
            char path[PATH_MAX], rot[8];
            d.rotational = std::strcmp(readFirstLine(fmtPath(path, "/sys/block/%s/queue/rotational", dev), rot), "1") == 0;
            disks_[diskCount_++] = d;
            return true;
        });
    }

    // Throughput per whole disk: disk.<dev|serial>.{rd_bps,wr_bps,max_bps}, plus disk.<mountpoint>.*
    // aliases so configs can reference "/" or "/mnt/data" directly without hardcoding drive serials.
    // /sys/block/<dev>/stat fields 3 and 7 are sectors read/written, always in 512-byte units.
    void sampleDiskIo(Snapshot &out, double dtSec) {
        KeyBuf key;
        for (int di = 0; di < diskCount_; ++di) {
            Disk &d = disks_[di];
            d.hasIo = false;
            if (!d.block) continue;
            char path[PATH_MAX], line[256];
            readFirstLine(fmtPath(path, "/sys/block/%s/stat", d.name), line);
            uint64_t f[7] = {};
            const char *p = line;
            int got = 0;
            for (; got < 7; ++got) {
                char *end = nullptr;
                f[got] = std::strtoull(p, &end, 10);
                if (end == p) break;
                p = end;
            }
            if (got < 7) continue;
            const uint64_t rd = f[2] * 512ull, wr = f[6] * 512ull;
            d.rdBps = d.wrBps = 0.0;
            if (d.hasPrev) {
                if (rd >= d.rd) d.rdBps = (rd - d.rd) / dtSec;
                if (wr >= d.wr) d.wrBps = (wr - d.wr) / dtSec;
            }
            d.rd = rd;
            d.wr = wr;
            d.hasPrev = true;
            d.maxBps = diskMaxBpsHint(d.name, d.rotational);
            d.hasIo = true;
            const char *names[2] = {d.name, d.serial[0] ? d.serial : nullptr};
            for (const char *name : names) {
                if (!name) continue;
                key.prefix("disk.", name, ".");
                out.set(key("rd_bps"), d.rdBps);
                out.set(key("wr_bps"), d.wrBps);
                out.set(key("max_bps"), d.maxBps);
            }
        }
        for (int mi = 0; mi < mountCount_; ++mi) {
            const Mount &m = mounts_[mi];
            const int di = m.fs >= 0 ? fs_[m.fs].disk : -1;
            if (di < 0 || !disks_[di].hasIo) continue;
            key.prefix("disk.", m.mp, ".");
            out.set(key("rd_bps"), disks_[di].rdBps);
            out.set(key("wr_bps"), disks_[di].wrBps);
            out.set(key("max_bps"), disks_[di].maxBps);
        }
    }

    // Filesystem usage per whole disk: disk.<dev>.{used_pct,used_gb,total_gb}
    // (all mounted partitions of the disk summed), the same under disk.<udev serial>.
    // for stable naming, disk.<mountpoint>. for mountpoint lookup (e.g. "/", "/mnt/data"),
    // plus disk.* for "/" to match the node_exporter keys. Usage moves slowly, so only re-stat every few seconds.
    void sampleDisks(Snapshot &out) {
        const auto now = std::chrono::steady_clock::now();
        if (!hasDiskSample_ || now - lastDiskTime_ >= std::chrono::seconds(5)) {
            lastDiskTime_ = now;
            hasDiskSample_ = true;
            refreshDisks();
            scanMounts();
        }
        writeDiskUsageKeys(out);
    }

    // Decodes /proc/mounts' octal escapes (\040 for a space) into out; false when it does not fit.
    template <size_t N>
    static bool unescapeMount(std::string_view in, char (&out)[N]) {
        size_t n = 0;
        for (size_t i = 0; i < in.size(); ++i) {
            if (n + 1 >= N) return false;
            if (in[i] == '\\' && i + 3 < in.size()) {
                char oct[4] = {in[i + 1], in[i + 2], in[i + 3], '\0'};
                out[n++] = static_cast<char>(std::strtol(oct, nullptr, 8));
                i += 3;
            } else {
                out[n++] = in[i];
            }
        }
        out[n] = '\0';
        return true;
    }

    void scanMounts() {
        fsCount_ = 0;
        mountCount_ = 0;
        hasRoot_ = false;
        for (int i = 0; i < diskCount_; ++i) {
            disks_[i].used = disks_[i].total = 0.0;
            disks_[i].hasUsage = false;
        }
        // Disks only named by a filesystem (not in /sys/block) are re-added below.
        int keep = 0;
        for (int i = 0; i < diskCount_; ++i) {
            if (disks_[i].block) disks_[keep++] = disks_[i];
        }
        diskCount_ = keep;

        LineReader lines("/proc/self/mounts");
        std::string_view line;
        while (lines.next(line)) {
            const size_t s1 = line.find(' ');
            if (s1 == std::string_view::npos) continue;
            const size_t s2 = line.find(' ', s1 + 1);
            const std::string_view src = line.substr(0, s1);
            const std::string_view mnt = line.substr(s1 + 1, s2 == std::string_view::npos ? std::string_view::npos : s2 - s1 - 1);
            if (src.substr(0, 5) != "/dev/" || mnt.empty()) continue;
            char srcPath[PATH_MAX], mp[192];
            if (!copyName(srcPath, src) || !unescapeMount(mnt, mp)) continue;
            char resolved[PATH_MAX];
            const char *devPath = ::realpath(srcPath, resolved) ? resolved : srcPath;
            const char *dev = std::strrchr(devPath, '/') + 1;  // srcPath starts with /dev/
            struct statvfs vfs {};
            if (::statvfs(mp, &vfs) != 0 || vfs.f_blocks == 0) continue;
            const double total = double(vfs.f_blocks) * vfs.f_frsize;
            const double used = double(vfs.f_blocks - vfs.f_bfree) * vfs.f_frsize;

            // The filesystem (btrfs subvolumes etc. share one) and its disk.
            int fsIdx = -1;
            for (int i = 0; i < fsCount_; ++i) {
                if (std::strcmp(fs_[i].dev, dev) == 0) fsIdx = i;
            }
            const bool newFs = fsIdx < 0;
            if (newFs && fsCount_ < kMaxFs) {
                Fs &f = fs_[fsCount_];
                if (copyName(f.dev, dev)) {
                    f.used = used;
                    f.total = total;
                    char diskName[32];
                    parentDiskOf(dev, diskName);
                    f.disk = findDisk(diskName);
                    if (f.disk < 0 && diskCount_ < kMaxDisks) {
                        disks_[diskCount_] = Disk{};
                        copyName(disks_[diskCount_].name, diskName);
                        f.disk = diskCount_++;
                    }
                    fsIdx = fsCount_++;
                    if (f.disk >= 0) {
                        Disk &d = disks_[f.disk];
                        d.used += used;
                        d.total += total;
                        d.hasUsage = true;
                    }
                }
            }
            if (mp[0] == '/' && mp[1] == '\0') {
                rootUsed_ = used;
                rootTotal_ = total;
                hasRoot_ = true;
            }
            if (mp[0] == '/' && mountCount_ < kMaxMounts) {
                // A mountpoint seen twice keeps its last line, as /proc/mounts shows the top one last.
                int mi = 0;
                while (mi < mountCount_ && std::strcmp(mounts_[mi].mp, mp) != 0) ++mi;
                if (mi == mountCount_) ++mountCount_;
                Mount &m = mounts_[mi];
                copyName(m.mp, mp);
                m.fs = fsIdx;
                m.used = used;
                m.total = total;
            }
        }
    }

    void writeDiskUsageKeys(Snapshot &out) const {
        KeyBuf key;
        if (hasRoot_) writeDiskUsage(out, "disk.", rootUsed_, rootTotal_);
        for (int i = 0; i < mountCount_; ++i) {
            writeDiskUsage(out, key.prefix("disk.", mounts_[i].mp, ".").view(), mounts_[i].used, mounts_[i].total);
        }
        // A disk's sum under its kernel name and its serial (two disks with one serial: summed).
        for (int i = 0; i < diskCount_; ++i) {
            const Disk &d = disks_[i];
            if (!d.hasUsage) continue;
            writeDiskUsage(out, key.prefix("disk.", d.name, ".").view(), d.used, d.total);
            if (d.serial[0] == '\0') continue;
            bool first = true;
            double used = 0.0, total = 0.0;
            for (int j = 0; j < diskCount_; ++j) {
                if (!disks_[j].hasUsage || std::strcmp(disks_[j].serial, d.serial) != 0) continue;
                if (j < i) first = false;
                used += disks_[j].used;
                total += disks_[j].total;
            }
            if (first) writeDiskUsage(out, key.prefix("disk.", d.serial, ".").view(), used, total);
        }
    }

    // Disk sums the cards show ("/+/mnt/data"): a filesystem mounted twice (btrfs subvolumes,
    // bind mounts) counts once for space, a disk named twice (kernel name, serial, mountpoint)
    // once for throughput.
    void writeDiskSums(Snapshot &out) const {
        KeyBuf key;
        for (const DiskSum &sum : diskSums_) {
            DiskSumTotals t;
            auto addDisk = [&](int di) {
                if (di >= 0 && disks_[di].hasIo) t.addDisk(disks_[di].name, disks_[di].rdBps, disks_[di].wrBps, disks_[di].maxBps);
            };
            for (const std::string &item : sum.items) {
                if (!item.empty() && item[0] == '/') {
                    const Mount *m = nullptr;
                    for (int i = 0; i < mountCount_; ++i) {
                        if (item == mounts_[i].mp) m = &mounts_[i];
                    }
                    if (!m || m->fs < 0) continue;
                    const Fs &fs = fs_[m->fs];
                    t.addFs(fs.dev, fs.used, fs.total);
                    addDisk(fs.disk);
                } else {
                    int di = findDisk(item);  // kernel name, or a udev serial
                    for (int i = 0; i < diskCount_; ++i) {
                        if (disks_[i].block && item == disks_[i].serial) di = i;
                    }
                    for (int i = 0; i < fsCount_; ++i) {
                        if (di >= 0 && fs_[i].disk == di) t.addFs(fs_[i].dev, fs_[i].used, fs_[i].total);
                    }
                    addDisk(di);
                }
            }
            t.write(out, key.prefix("disk.", sum.name, ".").view());
        }
    }

    // ---- Network ----------------------------------------------------------------------------

    static bool isVirtualNetDevice(std::string_view d) {
        static const char *const kPrefixes[] = {"lo", "docker", "veth", "br-", "virbr", "wg", "tun", "tap",
                                                "vmnet", "vboxnet", "zt", "tailscale", "cni", "flannel",
                                                "cali", "dummy", "ifb", "sit", "ip6tnl", "gre", "podman", "lxc"};
        for (const char *p : kPrefixes) {
            if (d.substr(0, std::strlen(p)) == p) return true;
        }
        return false;
    }

    // The interface's slot; a new one takes a free slot or one not seen in this sample.
    struct NetIf {
        char name[32] = {};
        uint64_t rx = 0, tx = 0;
        uint64_t seen = 0;  // the sample it was last listed in
    };
    NetIf *netSlot(const char *name, bool &isNew) {
        NetIf *victim = nullptr;
        for (NetIf &n : net_) {
            if (n.name[0] != '\0' && std::strcmp(n.name, name) == 0) {
                isNew = false;
                return &n;
            }
            if (!victim && (n.name[0] == '\0' || n.seen != netSample_)) victim = &n;
        }
        if (!victim || !copyName(victim->name, name)) return nullptr;
        isNew = true;
        return victim;
    }

    void sampleNetwork(Snapshot &out, double dtSec) {
        ++netSample_;
        double allRxBps = 0.0, allTxBps = 0.0;
        bool allUp = false;
        bool haveBest = false;
        double bestRate = -1.0;
        bool bestUp = false;
        double bestRx = 0.0, bestTx = 0.0;
        KeyBuf key;

        forEachDirEntry("/sys/class/net", [&](const char *iface) {
            if (std::strcmp(iface, "lo") == 0) return true;
            char path[PATH_MAX], oper[32], carrier[8], num[32];
            readFirstLine(fmtPath(path, "/sys/class/net/%s/operstate", iface), oper);
            readFirstLine(fmtPath(path, "/sys/class/net/%s/carrier", iface), carrier);
            const bool isUp = std::strcmp(oper, "up") == 0 || std::strcmp(carrier, "1") == 0;

            const uint64_t rx = std::strtoull(readFirstLine(fmtPath(path, "/sys/class/net/%s/statistics/rx_bytes", iface), num), nullptr, 10);
            const uint64_t tx = std::strtoull(readFirstLine(fmtPath(path, "/sys/class/net/%s/statistics/tx_bytes", iface), num), nullptr, 10);
            double rxBps = 0.0, txBps = 0.0;
            bool isNew = true;
            if (NetIf *slot = netSlot(iface, isNew)) {
                if (!isNew) {
                    if (rx >= slot->rx) rxBps = (rx - slot->rx) / dtSec;
                    if (tx >= slot->tx) txBps = (tx - slot->tx) / dtSec;
                }
                slot->rx = rx;
                slot->tx = tx;
                slot->seen = netSample_;
            }

            key.prefix("net.", iface, ".");
            out.set(key("up"), isUp);
            out.set(key("rx_bps"), rxBps);
            out.set(key("tx_bps"), txBps);

            if (!isVirtualNetDevice(iface)) {
                allUp = allUp || isUp;
                allRxBps += rxBps;
                allTxBps += txBps;
                const double rate = rxBps + txBps;
                if ((isUp && !bestUp) || (isUp == bestUp && rate > bestRate)) {
                    haveBest = true;
                    bestRate = rate;
                    bestUp = isUp;
                    bestRx = rxBps;
                    bestTx = txBps;
                }
            }
            return true;
        });

        out.set("net.all.up", allUp);
        out.set("net.all.rx_bps", allRxBps);
        out.set("net.all.tx_bps", allTxBps);
        if (haveBest) {
            out.set("net.auto.up", bestUp);
            out.set("net.auto.rx_bps", bestRx);
            out.set("net.auto.tx_bps", bestTx);
        }
    }

    std::string cpuTempPath_;                // found once, in the constructor
    std::vector<std::string> cpuFreqPaths_;  // scaling_cur_freq of every CPU with cpufreq, found once
    bool cpuFreqScanned_ = false;
    uint64_t prevCpuActive_ = 0;
    uint64_t prevCpuTotal_ = 0;
    bool hasPrevCpu_ = false;
    std::chrono::steady_clock::time_point lastNetTime_;

    NetIf net_[kMaxNet];
    uint64_t netSample_ = 0;

    Disk disks_[kMaxDisks];
    Disk prevDisks_[kMaxDisks];  // scratch for refreshDisks
    int diskCount_ = 0;
    Fs fs_[kMaxFs];
    int fsCount_ = 0;
    Mount mounts_[kMaxMounts];
    int mountCount_ = 0;
    double rootUsed_ = 0.0, rootTotal_ = 0.0;
    bool hasRoot_ = false;
    std::vector<DiskSum> diskSums_;  // set with the config
    std::chrono::steady_clock::time_point lastDiskTime_;
    bool hasDiskSample_ = false;

    void *nvmlHandle_ = nullptr;
    bool nvmlAttempted_ = false;
    bool nvmlReady_ = false;
    void *nvmlDev_ = nullptr;
    int (*fnInit_)() = nullptr;
    int (*fnShutdown_)() = nullptr;
    int (*fnGetHandle_)(unsigned int, void **) = nullptr;
    int (*fnGetUtil_)(void *, void *) = nullptr;
    int (*fnGetMem_)(void *, void *) = nullptr;
    int (*fnGetTemp_)(void *, int, unsigned int *) = nullptr;
};

}  // namespace

std::unique_ptr<ILocalSysProvider> PosixPlatform::createLocalSysProvider() {
    if (!enableLocalSys_) return nullptr;
    return std::make_unique<LinuxLocalSysProvider>();
}

}  // namespace yad
