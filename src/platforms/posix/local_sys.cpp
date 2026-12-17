#include "yad/posix_platform.hpp"
#include "yad/providers.hpp"

#include <algorithm>
#include <climits>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <unordered_set>
#include <unordered_map>
#include <vector>

namespace yad {

namespace {

static std::string readFirstLine(const std::string &path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return {};
    std::string line;
    std::getline(ifs, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
        line.pop_back();
    }
    return line;
}

static std::string findCpuTempPath() {
    static const char *kPreferred[] = {"coretemp", "k10temp", "zenpower", "acpitz"};
    DIR *dir = ::opendir("/sys/class/hwmon");
    if (!dir) return {};
    std::vector<std::string> entries;
    while (struct dirent *ent = ::readdir(dir)) {
        if (std::strncmp(ent->d_name, "hwmon", 5) == 0) entries.emplace_back(ent->d_name);
    }
    ::closedir(dir);

    for (const char *pref : kPreferred) {
        for (const auto &entry : entries) {
            const std::string base = "/sys/class/hwmon/" + entry;
            if (readFirstLine(base + "/name") == pref) {
                const std::string temp1 = base + "/temp1_input";
                std::ifstream test(temp1);
                if (test.good()) return temp1;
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
        const std::string line = readFirstLine("/proc/stat");
        std::istringstream iss(line);
        std::string tag;
        iss >> tag;
        double cpuPct = 0.0;
        if (tag == "cpu") {
            std::vector<uint64_t> cols;
            uint64_t v = 0;
            while (iss >> v) cols.push_back(v);
            if (cols.size() >= 4) {
                uint64_t total = 0;
                for (uint64_t c : cols) total += c;
                const uint64_t idle = cols[3] + (cols.size() > 4 ? cols[4] : 0);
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
            const std::string ts = readFirstLine(cpuTempPath_);
            char *end = nullptr;
            const double milliC = std::strtod(ts.c_str(), &end);
            if (end && end != ts.c_str() && milliC > 0) out.set("cpu.temp", milliC / 1000.0);
        }
    }

    // Same keys as the node_exporter provider: load.1m, load.pct (1-minute load per online CPU)
    // and cpu.freq_hz (the fastest core's current clock when cpufreq reports one), which the
    // load.detail line shows ("0.59 4.2G").
    void sampleLoad(Snapshot &out) {
        const std::string line = readFirstLine("/proc/loadavg");
        char *end = nullptr;
        const double load1 = std::strtod(line.c_str(), &end);
        if (!end || end == line.c_str()) return;
        const long nCpu = std::max(1L, ::sysconf(_SC_NPROCESSORS_ONLN));
        out.set("load.1m", load1);
        out.set("load.pct", std::clamp((100.0 * load1) / static_cast<double>(nCpu), 0.0, 100.0));

        if (cpuFreqPaths_.empty() && !cpuFreqScanned_) {
            cpuFreqScanned_ = true;
            if (DIR *dir = ::opendir("/sys/devices/system/cpu")) {
                while (struct dirent *ent = ::readdir(dir)) {
                    if (std::strncmp(ent->d_name, "cpu", 3) != 0 || ent->d_name[3] < '0' || ent->d_name[3] > '9') continue;
                    const std::string path = std::string("/sys/devices/system/cpu/") + ent->d_name +
                                             "/cpufreq/scaling_cur_freq";
                    if (::access(path.c_str(), R_OK) == 0) cpuFreqPaths_.push_back(path);
                }
                ::closedir(dir);
            }
        }
        double maxKHz = 0.0;
        for (const auto &path : cpuFreqPaths_) {
            maxKHz = std::max(maxKHz, std::strtod(readFirstLine(path).c_str(), nullptr));
        }
        if (maxKHz >= 1e5) out.set("cpu.freq_hz", maxKHz * 1e3);
    }

    void sampleMemory(Snapshot &out) {
        std::ifstream ifs("/proc/meminfo");
        if (!ifs.is_open()) return;
        uint64_t memTotalKb = 0, memAvailKb = 0, swapTotalKb = 0, swapFreeKb = 0;
        std::string line;
        while (std::getline(ifs, line)) {
            std::istringstream iss(line);
            std::string key;
            uint64_t val = 0;
            if (!(iss >> key >> val)) continue;
            if (key == "MemTotal:") memTotalKb = val;
            else if (key == "MemAvailable:") memAvailKb = val;
            else if (key == "SwapTotal:") swapTotalKb = val;
            else if (key == "SwapFree:") swapFreeKb = val;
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
            double tempC = -1.0;
            if (fnGetTemp_) {
                unsigned int t = 0;
                if (fnGetTemp_(nvmlDev_, 0, &t) == 0) {
                    tempC = double(t);
                    out.set("gpu.temp", tempC);
                }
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

        DIR *dir = ::opendir("/sys/class/drm");
        if (dir) {
            while (struct dirent *ent = ::readdir(dir)) {
                if (std::strncmp(ent->d_name, "card", 4) != 0 || std::strchr(ent->d_name, '-')) continue;
                const std::string devBase = std::string("/sys/class/drm/") + ent->d_name + "/device";
                const std::string busyStr = readFirstLine(devBase + "/gpu_busy_percent");
                if (!busyStr.empty()) {
                    const double busy = std::strtod(busyStr.c_str(), nullptr);
                    out.set("gpu.present", true);
                    out.set("gpu.util", busy);

                    const std::string uStr = readFirstLine(devBase + "/mem_info_vram_used");
                    const std::string tStr = readFirstLine(devBase + "/mem_info_vram_total");
                    if (!uStr.empty() && !tStr.empty()) {
                        const uint64_t vu = std::strtoull(uStr.c_str(), nullptr, 10);
                        const uint64_t vt = std::strtoull(tStr.c_str(), nullptr, 10);
                        if (vt > 0) {
                            out.set("gpu.mem_pct", (100.0 * vu) / double(vt));
                            out.set("gpu.mem_used_gb", vu / (1024.0 * 1024.0 * 1024.0));
                            out.set("gpu.mem_total_gb", vt / (1024.0 * 1024.0 * 1024.0));
                        }
                    }
                    ::closedir(dir);
                    return;
                }
            }
            ::closedir(dir);
        }

        out.set("gpu.util", 0.0);
        out.set("gpu.present", false);  // the detail lines show "N/A"
        out.set("gpu.mem_pct", 0.0);
    }

    // Map a block device name (partition or whole disk) to its whole-disk name.
    static std::string parentDiskOf(const std::string &dev) {
        const std::string sys = "/sys/class/block/" + dev;
        struct stat sb {};
        if (::stat((sys + "/partition").c_str(), &sb) != 0) return dev;  // already a disk
        char resolved[PATH_MAX];
        if (!::realpath(sys.c_str(), resolved)) return dev;
        std::string path = resolved;
        path.resize(path.find_last_of('/'));
        return path.substr(path.find_last_of('/') + 1);
    }

    // udev's ID_SERIAL_SHORT for a disk -- the same value node_exporter reports as
    // node_disk_info{serial=...}, so configs can use one stable key for local and remote hosts.
    static std::string udevSerialOf(const std::string &disk) {
        const std::string mm = readFirstLine("/sys/class/block/" + disk + "/dev");
        if (mm.empty()) return {};
        std::ifstream ifs("/run/udev/data/b" + mm);
        std::string line;
        while (std::getline(ifs, line)) {
            if (line.rfind("E:ID_SERIAL_SHORT=", 0) == 0) return line.substr(18);
        }
        return {};
    }

    // Whole disks under /sys/block with their udev serial and rotational flag. Refreshed with
    // the slow disk-usage pass so hotplugged disks show up within a few seconds.
    void refreshDiskMeta() {
        diskMeta_.clear();
        DIR *dir = ::opendir("/sys/block");
        if (!dir) return;
        while (struct dirent *ent = ::readdir(dir)) {
            const std::string dev = ent->d_name;
            if (dev[0] == '.' || dev.rfind("loop", 0) == 0 || dev.rfind("ram", 0) == 0 ||
                dev.rfind("zram", 0) == 0 || dev.rfind("sr", 0) == 0) {
                continue;
            }
            DiskMeta m;
            m.serial = udevSerialOf(dev);
            m.rotational = readFirstLine("/sys/block/" + dev + "/queue/rotational") == "1";
            diskMeta_[dev] = std::move(m);
        }
        ::closedir(dir);
    }

    // Throughput per whole disk: disk.<dev|serial>.{rd_bps,wr_bps,max_bps}, plus disk.<mountpoint>.*
    // aliases so configs can reference "/" or "/mnt/data" directly without hardcoding drive serials.
    // /sys/block/<dev>/stat fields 3 and 7 are sectors read/written, always in 512-byte units.
    void sampleDiskIo(Snapshot &out, double dtSec) {
        auto &byDisk = ioRates_;
        byDisk.clear();
        for (const auto &[dev, meta] : diskMeta_) {
            std::istringstream iss(readFirstLine("/sys/block/" + dev + "/stat"));
            uint64_t f[7] = {};
            for (auto &v : f) iss >> v;
            if (!iss) continue;
            const uint64_t rd = f[2] * 512ull, wr = f[6] * 512ull;
            double rdBps = 0.0, wrBps = 0.0;
            auto it = prevDiskIo_.find(dev);
            if (it != prevDiskIo_.end()) {
                if (rd >= it->second.rx) rdBps = (rd - it->second.rx) / dtSec;
                if (wr >= it->second.tx) wrBps = (wr - it->second.tx) / dtSec;
            }
            prevDiskIo_[dev] = {rd, wr};
            const double maxBps = diskMaxBpsHint(dev, meta.rotational);
            byDisk[dev] = {rdBps, wrBps, maxBps};
            for (const std::string *name : {&dev, meta.serial.empty() ? nullptr : &meta.serial}) {
                if (!name) continue;
                const std::string pfx = "disk." + *name + ".";
                out.set(pfx + "rd_bps", rdBps);
                out.set(pfx + "wr_bps", wrBps);
                out.set(pfx + "max_bps", maxBps);
            }
        }
        for (const auto &[mp, dev] : mountDisk_) {
            auto it = byDisk.find(dev);
            if (it == byDisk.end()) continue;
            const std::string pfx = "disk." + mp + ".";
            out.set(pfx + "rd_bps", it->second.rdBps);
            out.set(pfx + "wr_bps", it->second.wrBps);
            out.set(pfx + "max_bps", it->second.maxBps);
        }
    }

    // Filesystem usage per whole disk: disk.<dev>.{used_pct,used_gb,total_gb}
    // (all mounted partitions of the disk summed), the same under disk.<udev serial>.
    // for stable naming, disk.<mountpoint>. for mountpoint lookup (e.g. "/", "/mnt/data"),
    // plus disk.* for "/" to match the node_exporter keys. Usage moves slowly, so only re-stat every few seconds.
    void sampleDisks(Snapshot &out) {
        const auto now = std::chrono::steady_clock::now();
        if (hasDiskSample_ && now - lastDiskTime_ < std::chrono::seconds(5)) {
            for (const auto &kv : diskCache_) writeDiskUsage(out, kv.first, kv.second.used, kv.second.total);
            return;
        }
        lastDiskTime_ = now;
        hasDiskSample_ = true;
        diskCache_.clear();
        mountDisk_.clear();
        mountFs_.clear();
        fsUsage_.clear();
        refreshDiskMeta();

        std::ifstream ifs("/proc/self/mounts");
        if (!ifs.is_open()) return;
        std::unordered_set<std::string> seenFs;  // btrfs subvolumes etc. share one fs
        std::string line;
        while (std::getline(ifs, line)) {
            std::istringstream iss(line);
            std::string src, mnt;
            if (!(iss >> src >> mnt)) continue;
            if (src.rfind("/dev/", 0) != 0) continue;
            // /proc/mounts escapes spaces etc. as octal (\040)
            std::string mp;
            for (size_t i = 0; i < mnt.size(); ++i) {
                if (mnt[i] == '\\' && i + 3 < mnt.size()) {
                    mp.push_back(static_cast<char>(std::strtol(mnt.substr(i + 1, 3).c_str(), nullptr, 8)));
                    i += 3;
                } else {
                    mp.push_back(mnt[i]);
                }
            }
            char resolved[PATH_MAX];
            const std::string devPath = ::realpath(src.c_str(), resolved) ? std::string(resolved) : src;
            const std::string dev = devPath.substr(devPath.find_last_of('/') + 1);
            struct statvfs vfs {};
            if (::statvfs(mp.c_str(), &vfs) != 0 || vfs.f_blocks == 0) continue;
            const double total = double(vfs.f_blocks) * vfs.f_frsize;
            const double used = double(vfs.f_blocks - vfs.f_bfree) * vfs.f_frsize;
            const std::string disk = parentDiskOf(dev);
            if (mp == "/") diskCache_["disk."] = {used, total};
            if (!mp.empty() && mp[0] == '/') {
                const std::string mpPfx = "disk." + mp + ".";
                diskCache_[mpPfx] = {used, total};
                mountDisk_[mp] = disk;
                mountFs_[mp] = dev;
            }
            if (!seenFs.insert(dev).second) continue;
            fsUsage_[dev] = {used, total, disk};
            auto meta = diskMeta_.find(disk);
            const std::string serial = (meta != diskMeta_.end()) ? meta->second.serial : std::string();
            for (const std::string &name : {disk, serial}) {
                if (name.empty()) continue;
                const std::string dPfx = "disk." + name + ".";
                auto &d = diskCache_[dPfx];
                d.used += used;
                d.total += total;
            }
        }
        for (const auto &kv : diskCache_) writeDiskUsage(out, kv.first, kv.second.used, kv.second.total);
    }

    // Disk sums the cards show ("/+/mnt/data"): a filesystem mounted twice (btrfs subvolumes,
    // bind mounts) counts once for space, a disk named twice (kernel name, serial, mountpoint)
    // once for throughput.
    void writeDiskSums(Snapshot &out) const {
        for (const DiskSum &sum : diskSums_) {
            DiskSumTotals t;
            auto addDisk = [&](const std::string &disk) {
                auto io = ioRates_.find(disk);
                if (io != ioRates_.end()) t.addDisk(disk, io->second.rdBps, io->second.wrBps, io->second.maxBps);
            };
            for (const std::string &item : sum.items) {
                if (!item.empty() && item[0] == '/') {
                    auto m = mountFs_.find(item);
                    if (m == mountFs_.end()) continue;
                    auto fs = fsUsage_.find(m->second);
                    if (fs == fsUsage_.end()) continue;
                    t.addFs(m->second, fs->second.used, fs->second.total);
                    addDisk(fs->second.disk);
                } else {
                    std::string disk = item;  // kernel name, or a udev serial
                    for (const auto &[d, meta] : diskMeta_) {
                        if (meta.serial == item) disk = d;
                    }
                    for (const auto &[dev, fs] : fsUsage_) {
                        if (fs.disk == disk) t.addFs(dev, fs.used, fs.total);
                    }
                    addDisk(disk);
                }
            }
            t.write(out, "disk." + sum.name + ".");
        }
    }

    static bool isVirtualNetDevice(const std::string &d) {
        static const char *const kPrefixes[] = {"lo", "docker", "veth", "br-", "virbr", "wg", "tun", "tap",
                                                "vmnet", "vboxnet", "zt", "tailscale", "cni", "flannel",
                                                "cali", "dummy", "ifb", "sit", "ip6tnl", "gre", "podman", "lxc"};
        for (const char *p : kPrefixes) {
            if (d.rfind(p, 0) == 0) return true;
        }
        return false;
    }

    void sampleNetwork(Snapshot &out, double dtSec) {
        DIR *dir = ::opendir("/sys/class/net");
        if (!dir) return;
        double allRxBps = 0.0, allTxBps = 0.0;
        bool allUp = false;
        std::string bestIface;
        double bestRate = -1.0;
        bool bestUp = false;
        double bestRx = 0.0, bestTx = 0.0;

        while (struct dirent *ent = ::readdir(dir)) {
            if (ent->d_name[0] == '.' || std::strcmp(ent->d_name, "lo") == 0) continue;
            const std::string iface = ent->d_name;
            const std::string base = "/sys/class/net/" + iface;
            const std::string oper = readFirstLine(base + "/operstate");
            const std::string carrier = readFirstLine(base + "/carrier");
            const bool isUp = (oper == "up") || (carrier == "1");

            const uint64_t rx = std::strtoull(readFirstLine(base + "/statistics/rx_bytes").c_str(), nullptr, 10);
            const uint64_t tx = std::strtoull(readFirstLine(base + "/statistics/tx_bytes").c_str(), nullptr, 10);
            double rxBps = 0.0, txBps = 0.0;
            auto it = prevNet_.find(iface);
            if (it != prevNet_.end()) {
                if (rx >= it->second.rx) rxBps = (rx - it->second.rx) / dtSec;
                if (tx >= it->second.tx) txBps = (tx - it->second.tx) / dtSec;
            }
            prevNet_[iface] = {rx, tx};

            const std::string pfx = "net." + iface + ".";
            out.set(pfx + "up", isUp);
            out.set(pfx + "rx_bps", rxBps);
            out.set(pfx + "tx_bps", txBps);

            if (!isVirtualNetDevice(iface)) {
                allUp = allUp || isUp;
                allRxBps += rxBps;
                allTxBps += txBps;
                const double rate = rxBps + txBps;
                if ((isUp && !bestUp) || (isUp == bestUp && rate > bestRate)) {
                    bestIface = iface;
                    bestRate = rate;
                    bestUp = isUp;
                    bestRx = rxBps;
                    bestTx = txBps;
                }
            }
        }
        ::closedir(dir);

        out.set("net.all.up", allUp);
        out.set("net.all.rx_bps", allRxBps);
        out.set("net.all.tx_bps", allTxBps);
        if (!bestIface.empty()) {
            out.set("net.auto.up", bestUp);
            out.set("net.auto.rx_bps", bestRx);
            out.set("net.auto.tx_bps", bestTx);
        }
    }

    std::string cpuTempPath_;
    std::vector<std::string> cpuFreqPaths_;  // scaling_cur_freq of every CPU with cpufreq
    bool cpuFreqScanned_ = false;
    uint64_t prevCpuActive_ = 0;
    uint64_t prevCpuTotal_ = 0;
    bool hasPrevCpu_ = false;
    struct NetPrev { uint64_t rx = 0; uint64_t tx = 0; };
    std::unordered_map<std::string, NetPrev> prevNet_;
    std::chrono::steady_clock::time_point lastNetTime_;
    struct DiskUsage { double used = 0.0; double total = 0.0; };
    struct DiskMeta { std::string serial; bool rotational = false; };
    struct IoRates { double rdBps = 0.0; double wrBps = 0.0; double maxBps = 0.0; };
    struct FsUsage { double used = 0.0; double total = 0.0; std::string disk; };
    std::unordered_map<std::string, DiskMeta> diskMeta_;
    std::unordered_map<std::string, NetPrev> prevDiskIo_;  // rx = read bytes, tx = written bytes
    std::unordered_map<std::string, DiskUsage> diskCache_;
    std::unordered_map<std::string, std::string> mountDisk_;
    std::unordered_map<std::string, std::string> mountFs_;   // mountpoint -> filesystem device (sdc2)
    std::unordered_map<std::string, FsUsage> fsUsage_;       // filesystem device -> usage, disk
    std::unordered_map<std::string, IoRates> ioRates_;       // disk -> this sample's throughput
    std::vector<DiskSum> diskSums_;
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
