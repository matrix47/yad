#pragma once

#include "yad/function_ref.hpp"
#include "yad/text_buf.hpp"
#include "yad/types.hpp"
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace yad {

// Disk usage keys shared by the local and node_exporter providers:
// <pfx>used_pct, used_gb and total_gb (the "<pfx>detail" line shows them: "152/447G", "1.6/14.5T").
// pfx is the caller's buffer, so the keys need no other one; it is left as it was.
void writeDiskUsage(Snapshot &out, KeyBuf<> &pfx, double usedBytes, double totalBytes);

// A disk spec with two or more items ("/+/mnt/data", "sda, sdb") as a DiskSum; false for one item.
bool parseDiskSum(std::string_view spec, DiskSum &out);

// Adds up one DiskSum: a filesystem or disk already added is skipped. Keeps views of the names it
// is given, which must outlive it.
class DiskSumTotals {
public:
    void addFs(std::string_view fsId, double usedBytes, double totalBytes);
    void addDisk(std::string_view disk, double rdBps, double wrBps, double maxBps);
    // <pfx>{used_pct,used_gb,total_gb} once a filesystem was added, <pfx>{rd_bps,wr_bps,max_bps}
    // once a disk was; max_bps is the largest of the disks' hints.
    void write(Snapshot &out, KeyBuf<> &pfx) const;

private:
    // The names counted so far (a sum names a handful of items).
    static constexpr int kMax = 16;
    struct Names {
        std::string_view name[kMax];
        int n = 0;
        bool add(std::string_view s);  // false when it is already there (or no slot is left)
    };
    Names fs_, disks_;
    double used_ = 0.0, total_ = 0.0, rd_ = 0.0, wr_ = 0.0, max_ = 0.0;
};
// Whole-disk kernel name for a partition name: sdb1 -> sdb, nvme0n1p3 -> nvme0n1, mmcblk0p1 -> mmcblk0.
// A prefix of `dev`.
std::string_view diskOfPartition(std::string_view dev);
// A network device that is not a physical NIC (loopback, bridges, VPNs, containers): left out of
// the "all" and "auto" sums.
bool isVirtualNetDevice(std::string_view dev);
// Default top of the disk_activity graph scale (bytes/s): HDD 300 MB/s, SATA SSD 600 MB/s, NVMe 4 GB/s.
double diskMaxBpsHint(std::string_view dev, bool rotational);

// What one node_exporter scrape reports, before NodeExporterParser::endPoll turns it into keys.
// The tables keep their capacity: once they hold the biggest host's devices, scraping allocates
// nothing. Hosts share them: a parser holds one only while its scrape is in flight (the engine
// keeps one per scrape it runs at a time).
class NodeExporterScratch {
public:
    NodeExporterScratch();  // room for a typical host
    void clear();
    size_t bytes() const;  // the memory it holds

private:
    friend class NodeExporterParser;
    struct Fs {  // a partition (sdb1, md127, mapper/ubuntu--vg-ubuntu--lv)
        TextBuf<64> dev;
        double sizeBytes = -1.0;
        double freeBytes = -1.0;
    };
    struct Mount {  // a mountpoint (/volume1) other than "/"
        TextBuf<96> path;
        TextBuf<64> dev;
        double sizeBytes = -1.0;
        double availBytes = -1.0;
    };
    struct Disk {  // a whole disk (sdb)
        TextBuf<24> dev;
        TextBuf<40> serial;  // udev ID_SERIAL_SHORT
        double rdBytes = -1.0, wrBytes = -1.0;
        double rdBps = 0.0, wrBps = 0.0, maxBps = 0.0;  // set by endPoll
        bool hasIo = false;
        bool rotational = false;
        bool hasSpunDown = false;
        bool spunDown = false;  // textfile node_disk_spun_down
    };
    struct Net {
        TextBuf<16> dev;  // IFNAMSIZ
        double rxBytes = 0.0, txBytes = 0.0;
        double rxBps = 0.0, txBps = 0.0;  // set by endPoll
        bool hasRx = false, hasTx = false, up = false, hasUp = false;
    };
    struct HwmonChip {
        TextBuf<64> chip;
        TextBuf<24> name;
    };
    struct HwmonLabel {
        TextBuf<64> chip;
        TextBuf<20> sensor;
        TextBuf<24> label;
    };
    struct HwmonTemp {
        TextBuf<64> chip;
        TextBuf<20> sensor;
        double val = 0.0;
    };
    struct Gpu {
        TextBuf<8> idx;
        double utilPct = -1.0, tempC = -1.0, memUsedBytes = -1.0, memTotalBytes = -1.0, powerW = -1.0,
               powerLimitW = -1.0, memUtilPct = -1.0, encPct = -1.0, decPct = -1.0, fanPct = -1.0;
        int suspended = 0;
    };
    std::vector<Fs> fs;
    std::vector<Mount> mounts;
    std::vector<Disk> disks;
    std::vector<Net> nets;
    std::vector<HwmonChip> chips;
    std::vector<HwmonLabel> labels;
    std::vector<HwmonTemp> temps;  // in the order the exporter lists them
    std::vector<Gpu> gpus;
    // A line split across reads. Longer ones (no metric line comes near) are skipped.
    char line[1024];
    size_t lineLen = 0;
    bool lineTooLong = false;
};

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
    // Room for a host's history (network and disk counters), made now.
    void reserve(size_t nets, size_t disks);

    // A scrape: beginPoll with the tables to fill (without, the parser makes its own), feed the
    // body, endPoll. A failed scrape just ends with releaseScratch.
    void beginPoll(NodeExporterScratch *scratch = nullptr);
    void feed(const char *data, size_t len);
    void endPoll(double nowSec, Snapshot &out, bool alsoWriteUnprefixed = false);
    // The tables beginPoll was given, back for another scrape; nullptr when none.
    NodeExporterScratch *releaseScratch();
    // Forgets the counters rates are computed from, keeping the room for them.
    void forgetHistory();

    // Host-side timing from node_scrape_collector_duration_seconds of the last completed poll.
    // Collectors run in parallel on the host, so the slowest one ~= server wall time. -1 if absent.
    double serverSlowestMs() const { return lastSlowestMs_; }
    const char *serverSlowestCollector() const { return lastSlowestName_.c_str(); }

private:
    void processLine(std::string_view line);
    void computeRates(double dtSec);
    void writeMetrics(std::string_view pfx, double cpuPct, Snapshot &out) const;
    void pickAutoNetDevice();
    NodeExporterScratch &tables() { return *cur_; }
    const NodeExporterScratch &tables() const { return *cur_; }

    std::string prefix_;
    NodeExporterScratch *cur_ = nullptr;          // the tables of the scrape in flight
    std::unique_ptr<NodeExporterScratch> own_;    // made when beginPoll gets none

    double curSlowestSec_ = -1.0;
    TextBuf<32> curSlowestName_;
    double lastSlowestMs_ = -1.0;
    TextBuf<32> lastSlowestName_;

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
    TextBuf<64> rootDev_;  // the device mounted on "/"
    std::vector<DiskSum> diskSums_;

    double cpuTempC_ = -1.0;
    double thermalZoneCpuTempC_ = -1.0;
    int cpuTempPriority_ = 99;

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

    double gpuUtilPct_ = -1.0;
    double gpuTempC_ = -1.0;
    double gpuMemUsedBytes_ = -1.0;
    double gpuMemTotalBytes_ = -1.0;
    double gpuMemFreeBytes_ = -1.0;

    double prevTimeSec_ = -1.0;
    double prevCpuTotal_ = 0.0;
    double prevCpuIdle_ = 0.0;
    bool hasPrevCpu_ = false;
    uint64_t pollSeq_ = 0;

    // The last scrape's counters, for rates.
    struct PrevCounters {
        TextBuf<24> dev;
        double a = -1.0, b = -1.0;  // rx/tx bytes, or read/written bytes
    };
    std::vector<PrevCounters> prevNet_;
    std::vector<PrevCounters> prevDiskIo_;
    TextBuf<16> autoNetDev_;  // device aliased as "net.auto.*"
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
