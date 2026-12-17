#pragma once

#include "yad/function_ref.hpp"
#include "yad/text_buf.hpp"
#include "yad/types.hpp"
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace yad {

// Disk usage keys shared by the local and node_exporter providers:
// <pfx>used_pct, used_gb and total_gb (the "<pfx>detail" line shows them: "152/447G", "1.6/14.5T").
void writeDiskUsage(Snapshot &out, std::string_view pfx, double usedBytes, double totalBytes);

// A disk spec with two or more items ("/+/mnt/data", "sda, sdb") as a DiskSum; false for one item.
bool parseDiskSum(std::string_view spec, DiskSum &out);

// Adds up one DiskSum: a filesystem or disk already added is skipped.
class DiskSumTotals {
public:
    void addFs(std::string_view fsId, double usedBytes, double totalBytes);
    void addDisk(std::string_view disk, double rdBps, double wrBps, double maxBps);
    // <pfx>{used_pct,used_gb,total_gb} once a filesystem was added, <pfx>{rd_bps,wr_bps,max_bps}
    // once a disk was; max_bps is the largest of the disks' hints.
    void write(Snapshot &out, std::string_view pfx) const;

private:
    // The names counted so far, in fixed slots (a sum names a handful of items).
    static constexpr int kMax = 16;
    struct Names {
        char name[kMax][48] = {};
        int n = 0;
        bool add(std::string_view s);  // false when it is already there (or no slot is left)
    };
    Names fs_, disks_;
    double used_ = 0.0, total_ = 0.0, rd_ = 0.0, wr_ = 0.0, max_ = 0.0;
};
// Whole-disk kernel name for a partition name: sdb1 -> sdb, nvme0n1p3 -> nvme0n1, mmcblk0p1 -> mmcblk0.
std::string diskOfPartition(std::string_view dev);
// Default top of the disk_activity graph scale (bytes/s): HDD 300 MB/s, SATA SSD 600 MB/s, NVMe 4 GB/s.
double diskMaxBpsHint(std::string_view dev, bool rotational);

class NodeExporterParser {
public:
    // Optional prefix, e.g. "nas." so metrics become "nas.cpu.total", "nas.net.eth0.rx_bps", etc.
    void setPrefix(const std::string &prefix) { prefix_ = prefix; }
    const std::string &prefix() const { return prefix_; }
    // Frequency to show with load when the exporter reports none (CPUs without frequency scaling).
    void setFallbackCpuFreqHz(double hz) { fallbackCpuFreqHz_ = hz; }
    // Load that is always there on an idle host (e.g. kernel threads asleep in D state), subtracted from load.
    void setLoadBaseline(double load) { loadBaseline_ = load; }
    // Disk sums the cards show for this host (see DiskSum): kept across polls.
    void setDiskSums(std::vector<DiskSum> sums) { diskSums_ = std::move(sums); }

    void beginPoll();
    void feed(const char *data, size_t len);
    void endPoll(double nowSec, Snapshot &out, bool alsoWriteUnprefixed = false);

    // Host-side timing from node_scrape_collector_duration_seconds of the last completed poll.
    // Collectors run in parallel on the host, so the slowest one ~= server wall time. -1 if absent.
    double serverSlowestMs() const { return lastSlowestMs_; }
    const std::string &serverSlowestCollector() const { return lastSlowestName_; }

private:
    void processLine(std::string_view line);
    void writeMetrics(const std::string &pfx, double cpuPct, double dtSec, Snapshot &out) const;

    std::string prefix_;
    std::string lineBuf_;

    double curSlowestSec_ = -1.0;
    std::string curSlowestName_;
    double lastSlowestMs_ = -1.0;
    std::string lastSlowestName_;

    double cpuTotalSum_ = 0.0;
    double cpuIdleSum_ = 0.0;
    int cpuIdleCount_ = 0;
    bool sawCpu_ = false;

    double load1_ = 0.0;
    bool sawLoad_ = false;
    double maxCpuFreqHz_ = -1.0;
    double fallbackCpuFreqHz_ = 0.0;
    double loadBaseline_ = 0.0;

    double memTotalBytes_ = 0.0;
    double memAvailBytes_ = -1.0;
    double memFreeCacheBytes_ = 0.0;  // MemFree + Buffers + Cached, for kernels < 3.14 without MemAvailable
    double swapTotalBytes_ = 0.0;
    double swapFreeBytes_ = 0.0;
    bool sawMem_ = false;

    double fsRootSizeBytes_ = 0.0;
    double fsRootAvailBytes_ = 0.0;
    bool sawFsRootSize_ = false;
    bool sawFsRootAvail_ = false;
    struct FsSample {
        double sizeBytes = -1.0;
        double freeBytes = -1.0;
        std::string dev;  // curMount_: the filesystem's device (sdb1, md127, dm-1)
    };
    std::string rootDev_;  // the device mounted on "/"
    std::vector<DiskSum> diskSums_;
    std::unordered_map<std::string, FsSample> curFs_;          // partition (sdb1) -> sizes
    std::unordered_map<std::string, std::string> diskSerial_;  // disk (sdb) -> udev ID_SERIAL_SHORT
    std::unordered_map<std::string, bool> diskRotational_;      // disk (sdb) -> node_disk_info rotational
    std::unordered_map<std::string, FsSample> curMount_;  // mountpoint (/volume1) -> size, avail (in freeBytes)
    std::unordered_map<std::string, bool> diskSpunDown_;  // disk (sda) -> textfile node_disk_spun_down
    struct DiskIo {
        double rdBytes = -1.0;
        double wrBytes = -1.0;
    };
    std::unordered_map<std::string, DiskIo> curDiskIo_;   // disk (sdb) -> byte counters this poll
    std::unordered_map<std::string, DiskIo> prevDiskIo_;

    double cpuTempC_ = -1.0;
    double thermalZoneCpuTempC_ = -1.0;
    int cpuTempPriority_ = 99;
    std::unordered_map<std::string, std::string> hwmonChipNames_;
    std::unordered_map<std::string, std::string> hwmonLabels_;  // "chip/sensor" -> node_hwmon_sensor_label
    struct HwmonTempSample {
        std::string chip;
        std::string sensor;
        double val = 0.0;
    };
    std::vector<HwmonTempSample> hwmonTemps_;

    bool sawVoltAlarm_ = false;
    bool voltAlarm_ = false;
    bool sawBtrfs_ = false;
    double btrfsErrors_ = 0.0;
    bool sawSystemdFailed_ = false;
    double systemdFailed_ = 0.0;
    // Linux md RAID (node_md_*), summed over all arrays.
    bool sawMd_ = false;
    double mdDegraded_ = 0.0;
    double mdFailed_ = 0.0;
    double mdActive_ = 0.0;
    double mdRequired_ = 0.0;
    double bootTimeSec_ = -1.0;
    double scrapeTimeSec_ = -1.0;   // node_time_seconds: the host's clock at scrape time
    double driveTempMaxC_ = -1.0;   // hottest drivetemp sensor

    struct NetSample {
        double rxBytes = 0.0;
        double txBytes = 0.0;
        bool hasRx = false;
        bool hasTx = false;
        bool up = false;
        bool hasUp = false;
    };
    std::unordered_map<std::string, NetSample> curNet_;

    double gpuUtilPct_ = -1.0;
    double gpuTempC_ = -1.0;
    double gpuMemUsedBytes_ = -1.0;
    double gpuMemTotalBytes_ = -1.0;
    double gpuMemFreeBytes_ = -1.0;

    struct NodeGpuSample {
        double utilPct = -1.0;
        double tempC = -1.0;
        double memUsedBytes = -1.0;
        double memTotalBytes = -1.0;
        double powerW = -1.0;
        double powerLimitW = -1.0;
        double memUtilPct = -1.0;
        double encPct = -1.0;
        double decPct = -1.0;
        double fanPct = -1.0;
        int suspended = 0;
    };
    std::unordered_map<std::string, NodeGpuSample> curGpus_;

    double prevTimeSec_ = -1.0;
    double prevCpuTotal_ = 0.0;
    double prevCpuIdle_ = 0.0;
    bool hasPrevCpu_ = false;
    uint64_t pollSeq_ = 0;

    struct PrevNet {
        double rxBytes = 0.0;
        double txBytes = 0.0;
        bool valid = false;
    };
    std::unordered_map<std::string, PrevNet> prevNet_;
    std::string autoNetDev_;  // device aliased as "net.auto.*"
    void pickAutoNetDevice();
};

// Home Assistant's WebSocket API: authentication, the watched entities' states and changes.
// Messages are read in place (json_view.hpp) and replies built in a buffer sized when it is
// configured, so handling them allocates nothing.
class HaProtocol {
public:
    void configure(const std::string &token, const std::vector<std::string> &watchedEntities);
    void onConnected();
    void onDisconnected();

    bool isConnected() const { return connected_; }
    bool authFailed() const { return authFailed_; }
    const char *lastError() const { return lastError_.c_str(); }  // "" for none
    size_t watchedCount() const { return watched_.size(); }
    size_t replyCapacity() const { return out_.capacity(); }  // the biggest reply it sends

    // Handles one message; send(text) is called for each reply, with text valid during the call.
    // True when a watched entity's value changed.
    bool onTextMessage(std::string_view msg, FunctionRef<void(std::string_view)> send);

    // Keeps only the "ha." keys of `keys` (the ones cards read).
    void useKeys(const std::shared_ptr<const KeyTable> &keys) { states_.useKeys(keySubset(keys, "ha.")); }
    void mergeIntoSnapshot(Snapshot &out) const;
    // Forgets every entity state, e.g. once the connection has been down too long to trust them.
    void clearStates() { states_.clear(); }

private:
    bool isWatched(std::string_view entityId) const;
    void sendGetStatesAndSubscribe(FunctionRef<void(std::string_view)> send);

    std::string token_;
    std::vector<std::string> watched_;  // sorted
    std::string out_;                   // the reply being built; reserved for the biggest one
    bool connected_ = false;
    bool authenticated_ = false;
    bool authFailed_ = false;
    int nextId_ = 1;
    int getStatesId_ = -1;
    int subEntitiesId_ = -1;
    TextBuf<96> lastError_;
    Snapshot states_;
};

}  // namespace yad
