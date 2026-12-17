// Disk sums ("disk": "/+/mnt/data") are computed by the provider, each filesystem and each disk
// counted once however many items of the sum name it.

#include "yad/providers.hpp"

#include <cmath>
#include <cstdio>
#include <string>

using namespace yad;

static int g_failures = 0;

static void expectNum(const Snapshot &s, const std::string &key, double want) {
    bool ok = false;
    const double got = s.getDouble(key, 0.0, &ok);
    if (!ok || std::fabs(got - want) > 1e-6 * std::max(1.0, std::fabs(want))) {
        std::printf("FAIL %s: expected %g, got %s%g\n", key.c_str(), want, ok ? "" : "(missing) ", got);
        ++g_failures;
    }
}

static void expectMissing(const Snapshot &s, const std::string &key) {
    if (s.contains(key)) {
        std::printf("FAIL %s should not be published\n", key.c_str());
        ++g_failures;
    }
}

static void feed(NodeExporterParser &p, const std::string &text, double nowSec, Snapshot &out) {
    p.beginPoll();
    p.feed(text.data(), text.size());
    p.endPoll(nowSec, out);
}

static std::string metrics(double nvmeRead, double sdaRead, double sdaWrite) {
    constexpr double G = 1024.0 * 1024.0 * 1024.0;
    char buf[4096];
    std::snprintf(buf, sizeof(buf),
                  "node_disk_info{device=\"nvme0n1\",rotational=\"0\",serial=\"NV1\"} 1\n"
                  "node_disk_info{device=\"sda\",rotational=\"1\",serial=\"SER1\"} 1\n"
                  "node_disk_read_bytes_total{device=\"nvme0n1\"} %.0f\n"
                  "node_disk_written_bytes_total{device=\"nvme0n1\"} 0\n"
                  "node_disk_read_bytes_total{device=\"sda\"} %.0f\n"
                  "node_disk_written_bytes_total{device=\"sda\"} %.0f\n"
                  // btrfs: "/" and "/home" are subvolumes of one filesystem on nvme0n1p2
                  "node_filesystem_size_bytes{device=\"/dev/nvme0n1p2\",fstype=\"btrfs\",mountpoint=\"/\"} %.0f\n"
                  "node_filesystem_avail_bytes{device=\"/dev/nvme0n1p2\",fstype=\"btrfs\",mountpoint=\"/\"} %.0f\n"
                  "node_filesystem_free_bytes{device=\"/dev/nvme0n1p2\",fstype=\"btrfs\",mountpoint=\"/\"} %.0f\n"
                  "node_filesystem_size_bytes{device=\"/dev/nvme0n1p2\",fstype=\"btrfs\",mountpoint=\"/home\"} %.0f\n"
                  "node_filesystem_avail_bytes{device=\"/dev/nvme0n1p2\",fstype=\"btrfs\",mountpoint=\"/home\"} %.0f\n"
                  "node_filesystem_free_bytes{device=\"/dev/nvme0n1p2\",fstype=\"btrfs\",mountpoint=\"/home\"} %.0f\n"
                  // two partitions of sda
                  "node_filesystem_size_bytes{device=\"/dev/sda1\",fstype=\"ext4\",mountpoint=\"/data\"} %.0f\n"
                  "node_filesystem_avail_bytes{device=\"/dev/sda1\",fstype=\"ext4\",mountpoint=\"/data\"} %.0f\n"
                  "node_filesystem_free_bytes{device=\"/dev/sda1\",fstype=\"ext4\",mountpoint=\"/data\"} %.0f\n"
                  "node_filesystem_size_bytes{device=\"/dev/sda2\",fstype=\"ext4\",mountpoint=\"/backup\"} %.0f\n"
                  "node_filesystem_avail_bytes{device=\"/dev/sda2\",fstype=\"ext4\",mountpoint=\"/backup\"} %.0f\n"
                  "node_filesystem_free_bytes{device=\"/dev/sda2\",fstype=\"ext4\",mountpoint=\"/backup\"} %.0f\n",
                  nvmeRead, sdaRead, sdaWrite,
                  100 * G, 40 * G, 40 * G, 100 * G, 40 * G, 40 * G,
                  1000 * G, 250 * G, 250 * G, 500 * G, 400 * G, 400 * G);
    return buf;
}

int main() {
    DiskSum sum;
    if (!parseDiskSum(" / + /mnt/data ", sum) || sum.name != "/+/mnt/data" || sum.items.size() != 2) {
        std::printf("FAIL parseDiskSum \"/ + /mnt/data\" -> \"%s\"\n", sum.name.c_str());
        ++g_failures;
    }
    if (!parseDiskSum("sda,sdb", sum) || sum.name != "sda+sdb") {
        std::printf("FAIL parseDiskSum \"sda,sdb\" -> \"%s\"\n", sum.name.c_str());
        ++g_failures;
    }
    if (parseDiskSum("/mnt/data", sum) || parseDiskSum("sda+", sum)) {
        std::printf("FAIL one item is no sum\n");
        ++g_failures;
    }

    NodeExporterParser p;
    p.setPrefix("nas.");
    std::vector<DiskSum> sums;
    for (const char *spec : {"/+/home", "/+/data", "sda+SER1", "/home+nvme0n1", "/data+/backup", "sda+/data",
                             "/+/nowhere"}) {
        parseDiskSum(spec, sum);
        sums.push_back(sum);
    }
    p.setDiskSums(sums);

    Snapshot s;
    feed(p, metrics(0, 0, 0), 100.0, s);
    feed(p, metrics(4000, 2000, 6000), 102.0, s);  // 2 s later: nvme reads 2000 B/s, sda 1000 / 3000 B/s

    // The same btrfs filesystem under two mountpoints: counted once.
    expectNum(s, "nas.disk./+/home.total_gb", 100);
    expectNum(s, "nas.disk./+/home.used_pct", 60);
    expectNum(s, "nas.disk./+/home.rd_bps", 2000);
    // Two different disks.
    expectNum(s, "nas.disk./+/data.total_gb", 1100);
    expectNum(s, "nas.disk./+/data.used_gb", 60 + 750);
    expectNum(s, "nas.disk./+/data.rd_bps", 3000);
    expectNum(s, "nas.disk./+/data.wr_bps", 3000);
    expectNum(s, "nas.disk./+/data.max_bps", diskMaxBpsHint("nvme0n1", false));
    // A disk under its kernel name and its serial: once, all its partitions.
    expectNum(s, "nas.disk.sda+SER1.total_gb", 1500);
    expectNum(s, "nas.disk.sda+SER1.rd_bps", 1000);
    // A mountpoint and the disk it is on.
    expectNum(s, "nas.disk./home+nvme0n1.total_gb", 100);
    expectNum(s, "nas.disk./home+nvme0n1.rd_bps", 2000);
    // Two partitions of one disk: both filesystems, the disk's throughput once.
    expectNum(s, "nas.disk./data+/backup.total_gb", 1500);
    expectNum(s, "nas.disk./data+/backup.used_gb", 750 + 100);
    expectNum(s, "nas.disk./data+/backup.wr_bps", 3000);
    expectNum(s, "nas.disk.sda+/data.total_gb", 1500);
    // An unknown item adds nothing.
    expectNum(s, "nas.disk./+/nowhere.total_gb", 100);
    expectMissing(s, "nas.disk./+/nowhere+x.total_gb");

    if (g_failures == 0) std::printf("disk_sum: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
