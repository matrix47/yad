// Tests for HostPie metrics (disk.all_max_*, net.all_max_*, gpu.max_pct), Framebuffer::fillPie,
// and HostPieCard rendering (title color for ok/problem/disconnected, 5 pie charts, empty 6th slot).

#include "yad/config.hpp"
#include "yad/exporter_poller.hpp"
#include "yad/fb.hpp"
#include "yad/providers.hpp"
#include "yad/view.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

using namespace yad;

static int g_failures = 0;

static void expectNum(const Snapshot &s, const std::string &key, double want) {
    bool ok = false;
    const double got = s.getDouble(key, 0.0, &ok);
    if (!ok || std::fabs(got - want) > 1e-4 * std::max(1.0, std::fabs(want))) {
        std::printf("FAIL %s: expected %g, got %s%g\n", key.c_str(), want, ok ? "" : "(missing) ", got);
        ++g_failures;
    }
}

static void feed(NodeExporterParser &p, const std::string &text, double nowSec, Snapshot &out) {
    p.beginPoll();
    p.feed(text.data(), text.size());
    p.endPoll(nowSec, out);
}

static bool hasColorNear(const Framebuffer &fb, int x0, int y0, int x1, int y1,
                         uint8_t r, uint8_t g, uint8_t b, int tol = 18) {
    for (int y = y0; y <= y1; ++y) {
        const uint32_t *row = fb.data32() + static_cast<size_t>(y) * fb.width();
        for (int x = x0; x <= x1; ++x) {
            const uint32_t px = row[x];
            const int pr = static_cast<int>((px >> 16) & 0xFF);
            const int pg = static_cast<int>((px >> 8) & 0xFF);
            const int pb = static_cast<int>(px & 0xFF);
            if (std::abs(pr - r) <= tol && std::abs(pg - g) <= tol && std::abs(pb - b) <= tol) {
                return true;
            }
        }
    }
    return false;
}

static void testProviderMetrics() {
    NodeExporterParser p;
    p.setPrefix("nas.");
    Snapshot s;

    const char *m0 =
        "node_cpu_seconds_total{cpu=\"0\",mode=\"user\"} 100\n"
        "node_cpu_seconds_total{cpu=\"0\",mode=\"idle\"} 100\n"
        "node_disk_info{device=\"sda\",rotational=\"1\"} 1\n"
        "node_disk_info{device=\"nvme0n1\",rotational=\"0\"} 1\n"
        "node_disk_read_bytes_total{device=\"sda\"} 0\n"
        "node_disk_written_bytes_total{device=\"sda\"} 0\n"
        "node_disk_read_bytes_total{device=\"sda1\"} 0\n"
        "node_disk_written_bytes_total{device=\"sda1\"} 0\n"
        "node_disk_read_bytes_total{device=\"nvme0n1\"} 0\n"
        "node_disk_written_bytes_total{device=\"nvme0n1\"} 0\n"
        "node_disk_read_bytes_total{device=\"loop0\"} 0\n"
        "node_disk_written_bytes_total{device=\"loop0\"} 0\n"
        "node_disk_info{device=\"dm-0\",rotational=\"0\"} 1\n"
        "node_disk_read_bytes_total{device=\"dm-0\"} 0\n"
        "node_disk_written_bytes_total{device=\"dm-0\"} 0\n"
        "node_disk_read_bytes_total{device=\"md127\"} 0\n"
        "node_disk_written_bytes_total{device=\"md127\"} 0\n"
        "node_network_up{device=\"eth0\"} 1\n"
        "node_network_speed_bytes{device=\"eth0\"} 125000000\n"
        "node_network_receive_bytes_total{device=\"eth0\"} 0\n"
        "node_network_transmit_bytes_total{device=\"eth0\"} 0\n"
        "node_network_up{device=\"wlan0\"} 1\n"
        "node_network_speed_bytes{device=\"wlan0\"} -1\n"
        "node_network_receive_bytes_total{device=\"wlan0\"} 0\n"
        "node_network_transmit_bytes_total{device=\"wlan0\"} 0\n"
        "node_network_up{device=\"docker0\"} 1\n"
        "node_network_receive_bytes_total{device=\"docker0\"} 0\n"
        "node_network_transmit_bytes_total{device=\"docker0\"} 0\n"
        "node_gpu_suspended{gpu=\"0\"} 1\n"
        "node_gpu_utilization_ratio{gpu=\"0\"} 0.99\n"
        "node_gpu_suspended{gpu=\"1\"} 0\n"
        "node_gpu_utilization_ratio{gpu=\"1\"} 0.40\n"
        "node_gpu_memory_used_bytes{gpu=\"1\"} 600\n"
        "node_gpu_memory_total_bytes{gpu=\"1\"} 1000\n";
    feed(p, m0, 100.0, s);

    // 2s later:
    // - sda (HDD, max 75 MB/s): rd=30MB/s, wr=15MB/s -> 45 MB/s = 60%
    // - sda1 (partition, ignored even if huge)
    // - loop0 (virtual, ignored even if huge)
    // - dm-0 (LUKS/LVM on nvme0n1: 400 MB/s against a 150 MB/s SSD hint would read 100%) and
    //   md127 (RAID over member drives): stacked, ignored
    // - nvme0n1 (NVMe, max 300 MB/s): rd=150MB/s -> 50% (the highest throughput, not the highest %)
    // - eth0 (125 MB/s link): rx=25 MB/s, tx=50 MB/s -> max=50 MB/s = 40%
    // - wlan0 (Wi-Fi -> 300 Mbit/s = 37.5 MB/s): rx=30 MB/s -> 80%, the max of all adapters
    // - docker0 (virtual, ignored even if huge)
    // - gpu 0 suspended (ignored), gpu 1 util=40%, mem=60% -> max=60%
    const char *m1 =
        "node_cpu_seconds_total{cpu=\"0\",mode=\"user\"} 101\n"
        "node_cpu_seconds_total{cpu=\"0\",mode=\"idle\"} 101\n"
        "node_disk_info{device=\"sda\",rotational=\"1\"} 1\n"
        "node_disk_info{device=\"nvme0n1\",rotational=\"0\"} 1\n"
        "node_disk_read_bytes_total{device=\"sda\"} 60000000\n"
        "node_disk_written_bytes_total{device=\"sda\"} 30000000\n"
        "node_disk_read_bytes_total{device=\"sda1\"} 9000000000\n"
        "node_disk_written_bytes_total{device=\"sda1\"} 0\n"
        "node_disk_read_bytes_total{device=\"nvme0n1\"} 300000000\n"
        "node_disk_written_bytes_total{device=\"nvme0n1\"} 0\n"
        "node_disk_read_bytes_total{device=\"loop0\"} 9000000000\n"
        "node_disk_written_bytes_total{device=\"loop0\"} 0\n"
        "node_disk_info{device=\"dm-0\",rotational=\"0\"} 1\n"
        "node_disk_read_bytes_total{device=\"dm-0\"} 800000000\n"
        "node_disk_written_bytes_total{device=\"dm-0\"} 0\n"
        "node_disk_read_bytes_total{device=\"md127\"} 9000000000\n"
        "node_disk_written_bytes_total{device=\"md127\"} 0\n"
        "node_network_up{device=\"eth0\"} 1\n"
        "node_network_speed_bytes{device=\"eth0\"} 125000000\n"
        "node_network_receive_bytes_total{device=\"eth0\"} 50000000\n"
        "node_network_transmit_bytes_total{device=\"eth0\"} 100000000\n"
        "node_network_up{device=\"wlan0\"} 1\n"
        "node_network_speed_bytes{device=\"wlan0\"} -1\n"
        "node_network_receive_bytes_total{device=\"wlan0\"} 60000000\n"
        "node_network_transmit_bytes_total{device=\"wlan0\"} 0\n"
        "node_network_up{device=\"docker0\"} 1\n"
        "node_network_receive_bytes_total{device=\"docker0\"} 9000000000\n"
        "node_network_transmit_bytes_total{device=\"docker0\"} 0\n"
        "node_gpu_suspended{gpu=\"0\"} 1\n"
        "node_gpu_utilization_ratio{gpu=\"0\"} 0.99\n"
        "node_gpu_suspended{gpu=\"1\"} 0\n"
        "node_gpu_utilization_ratio{gpu=\"1\"} 0.40\n"
        "node_gpu_memory_used_bytes{gpu=\"1\"} 600\n"
        "node_gpu_memory_total_bytes{gpu=\"1\"} 1000\n";
    feed(p, m1, 102.0, s);

    expectNum(s, "nas.disk.all_max_bps", 150e6);
    expectNum(s, "nas.disk.all_max_pct", 60.0);
    expectNum(s, "nas.net.all_max_bps", 50e6);
    expectNum(s, "nas.net.all_max_pct", 80.0);
    expectNum(s, "nas.gpu.max_pct", 60.0);
}

static void testSystemdIgnore() {
    const char *onlyExpected =
        "node_systemd_units{state=\"failed\"} 1\n"
        "node_systemd_unit_state{name=\"synoindex-checkpackage.service\",state=\"failed\",type=\"oneshot\"} 1\n"
        "node_systemd_unit_state{name=\"sshd.service\",state=\"failed\",type=\"simple\"} 0\n";
    const char *withUnexpected =
        "node_systemd_units{state=\"failed\"} 2\n"
        "node_systemd_unit_state{name=\"synoindex-checkpackage.service\",state=\"failed\",type=\"oneshot\"} 1\n"
        "node_systemd_unit_state{name=\"sshd.service\",state=\"failed\",type=\"simple\"} 1\n";

    // Without ignore list: reports unhealthy.
    {
        NodeExporterParser p;
        p.setPrefix("syno.");
        Snapshot s;
        feed(p, onlyExpected, 100.0, s);
        if (s.getBool("syno.health.systemd_ok", true)) {
            std::printf("FAIL systemd_ok should be false without ignore list\n");
            ++g_failures;
        }
    }
    // With ignore list: expected unit alone is OK; any other failed unit is not OK.
    {
        NodeExporterParser p;
        p.setPrefix("syno.");
        p.setSystemdIgnore({"synoindex-checkpackage.service"});
        Snapshot s;
        feed(p, onlyExpected, 100.0, s);
        if (!s.getBool("syno.health.systemd_ok", false)) {
            std::printf("FAIL systemd_ok should be true when only ignored unit failed\n");
            ++g_failures;
        }
        Snapshot s2;
        feed(p, withUnexpected, 102.0, s2);
        if (s2.getBool("syno.health.systemd_ok", true)) {
            std::printf("FAIL systemd_ok should be false when non-ignored unit also failed\n");
            ++g_failures;
        }
    }
}

static bool hasCollector(const std::string &qs, const char *name) {
    return qs.find(std::string("collect[]=") + name) != std::string::npos;
}

static void testHealthExporterCollectors() {
    const char *json = R"({
        "rows": [{
            "height": 48,
            "columns": [
                { "width": 48, "card_type": "host_pie",
                  "card_params": { "source_host": "box", "health_exporter": "local", "health_checks": "btrfs" } },
                { "width": 48, "card_type": "host_pie",
                  "card_params": { "source_host": "box2", "health_exporter": "nas", "health_checks": "mdadm" } }
            ]
        }]
    })";
    DashboardConfig cfg;
    std::string err;
    if (!DashboardConfig::loadFromJson(json, cfg, &err)) {
        std::printf("FAIL config load: %s\n", err.c_str());
        ++g_failures;
        return;
    }
    // No local sensors: the first exporter ("nas") is the fallback that writes unprefixed keys,
    // so health_exporter "local" asks it for btrfs; box itself is not asked for health checks.
    const std::string nas = buildCollectSuffix(cfg, "nas", true, false);
    const std::string box = buildCollectSuffix(cfg, "box", false, false);
    if (!hasCollector(nas, "btrfs")) {
        std::printf("FAIL health_exporter local: fallback exporter not asked for btrfs (%s)\n", nas.c_str());
        ++g_failures;
    }
    if (!hasCollector(nas, "mdadm")) {
        std::printf("FAIL health_exporter nas: not asked for mdadm (%s)\n", nas.c_str());
        ++g_failures;
    }
    if (hasCollector(box, "btrfs") || !hasCollector(box, "cpu")) {
        std::printf("FAIL box collectors: %s\n", box.c_str());
        ++g_failures;
    }
    // With local sensors there is no fallback exporter: "local" names none of them.
    if (hasCollector(buildCollectSuffix(cfg, "nas", false, true), "btrfs")) {
        std::printf("FAIL health_exporter local with local sensors asked nas for btrfs\n");
        ++g_failures;
    }
}

static void testCardRendering() {
    const char *json = R"({
        "theme": { "outer_margin": 0, "row_gap": 0, "background": "#0a0f16" },
        "rows": [{
            "height": 48,
            "gap": 0,
            "columns": [
                { "width": 48, "ninepatch": "compact.9.png", "card_type": "host_pie",
                  "card_params": { "source_host": "okhost" } },
                { "width": 48, "ninepatch": "compact.9.png", "card_type": "host_pie",
                  "card_params": { "source_host": "badhost", "health_exporter": "badhost_h", "health_checks": "btrfs,systemd" } },
                { "width": 48, "ninepatch": "compact.9.png", "card_type": "host_pie",
                  "card_params": { "source_host": "offhost" } }
            ]
        }]
    })";
    DashboardConfig cfg;
    std::string err;
    if (!DashboardConfig::loadFromJson(json, cfg, &err)) {
        std::printf("FAIL config load: %s\n", err.c_str());
        ++g_failures;
        return;
    }

    DashboardView view(144, 48, PixelFormat::RGB32);
    view.setConfig(cfg);

    Snapshot snap;
    snap.set("okhost.cpu.total", 100.0);
    snap.set("okhost.gpu.max_pct", 100.0);
    snap.set("okhost.mem.used_pct", 100.0);
    snap.set("okhost.swap.used_pct", 10.0);
    snap.set("okhost.disk.all_max_pct", 100.0);
    snap.set("okhost.net.all_max_pct", 100.0);
    snap.set("okhost.health.systemd_ok", true);
    snap.set("okhost.health.btrfs_ok", true);

    snap.set("badhost.cpu.total", 50.0);
    snap.set("badhost_h.health.btrfs_ok", false);

    // offhost has no keys -> disconnected (grey title)

    view.render(snap, 1000);
    const Framebuffer &fb = view.framebuffer();

    // Title rows: green on okhost, red on badhost, grey on offhost.
    if (!hasColorNear(fb, 0, 0, 47, 13, 0x34, 0xc7, 0x59)) {
        std::printf("FAIL okhost title is not green\n");
        ++g_failures;
    }
    if (!hasColorNear(fb, 48, 0, 95, 13, 0xff, 0x3b, 0x30)) {
        std::printf("FAIL badhost title is not red\n");
        ++g_failures;
    }
    if (!hasColorNear(fb, 96, 0, 143, 13, 0x7d, 0x8f, 0xa3)) {
        std::printf("FAIL offhost title is not grey\n");
        ++g_failures;
    }
    // 100% component colors present on okhost pie area.
    if (!hasColorNear(fb, 0, 14, 47, 47, 0xff, 0xd6, 0x0a)) {
        std::printf("FAIL CPU yellow pie missing\n");
        ++g_failures;
    }
    if (!hasColorNear(fb, 0, 14, 47, 47, 0x34, 0xc7, 0x59)) {
        std::printf("FAIL GPU green pie missing\n");
        ++g_failures;
    }
    if (!hasColorNear(fb, 0, 14, 47, 47, 0x0a, 0x84, 0xff)) {
        std::printf("FAIL Memory blue pie missing\n");
        ++g_failures;
    }
    if (!hasColorNear(fb, 0, 14, 47, 47, 0xe8, 0x4f, 0xe0)) {
        std::printf("FAIL Disk magenta pie missing\n");
        ++g_failures;
    }
    if (!hasColorNear(fb, 0, 14, 47, 47, 0x32, 0xd4, 0xde)) {
        std::printf("FAIL Network cyan pie missing\n");
        ++g_failures;
    }
    // Verify 6th pie slot (bottom-right of okhost) stays empty (no track/component color).
    if (hasColorNear(fb, 34, 34, 43, 43, 0x2c, 0x35, 0x40, 6)) {
        std::printf("FAIL 6th pie slot should be empty\n");
        ++g_failures;
    }

    // Verify strip rendering produces identical output.
    DashboardView stripView(144, 48, PixelFormat::RGB32, 8);
    stripView.setConfig(cfg);
    stripView.prepareFrame(snap, 1000);
    for (int y = 0; y < 48; y += 8) {
        stripView.renderStrip(snap, y, 8);
        const uint32_t *fullRow = fb.data32() + static_cast<size_t>(y) * 144;
        const uint32_t *stripRow = stripView.pixels32();
        if (std::memcmp(fullRow, stripRow, static_cast<size_t>(8) * 144 * sizeof(uint32_t)) != 0) {
            std::printf("FAIL strip render mismatch at y=%d\n", y);
            ++g_failures;
            break;
        }
    }
    // Regression test for fillPie: tiny frac (~0.1%) must not leak a vertical line down to 6 o'clock,
    // and near-full frac (~99.9%) must not leave a vertical track line down to 6 o'clock.
    {
        Framebuffer pfb(64, 32, PixelFormat::RGB32);
        pfb.clear(Color::rgba(0, 0, 0));
        const Color track = Color::rgba(0x2c, 0x35, 0x40);
        const Color wedge = Color::rgba(0xff, 0xd6, 0x0a);
        pfb.fillPie(16.0f, 16.0f, 12.0f, 0.001f, track, wedge);
        if (hasColorNear(pfb, 13, 19, 19, 27, 0xff, 0xd6, 0x0a, 60)) {
            std::printf("FAIL fillPie(0.001) leaked wedge into bottom half\n");
            ++g_failures;
        }
        pfb.fillPie(48.0f, 16.0f, 12.0f, 0.999f, track, wedge);
        if (hasColorNear(pfb, 45, 19, 51, 27, 0x2c, 0x35, 0x40, 20)) {
            std::printf("FAIL fillPie(0.999) leaked track into bottom half\n");
            ++g_failures;
        }
    }
}

int main() {
    testProviderMetrics();
    testSystemdIgnore();
    testHealthExporterCollectors();
    testCardRendering();
    if (g_failures > 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("host_pie_test OK\n");
    return 0;
}
