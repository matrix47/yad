// Detail lines are formatted from numeric snapshot keys (yad/detail_format.hpp). The expected
// strings are the ones the providers wrote into the snapshot before they only published numbers.

#include "yad/detail_format.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace yad;

static int g_failures = 0;

static void expect(const Snapshot &s, const char *key, const char *want) {
    char buf[64];
    const bool ok = formatDetail(s, key, buf, sizeof(buf));
    if (!want) {
        if (ok) {
            std::printf("FAIL %s: expected no detail, got \"%s\"\n", key, buf);
            ++g_failures;
        }
        return;
    }
    if (!ok || std::string(buf) != want) {
        std::printf("FAIL %s: expected \"%s\", got %s\"%s\"\n", key, want, ok ? "" : "(none) ", buf);
        ++g_failures;
    }
}

static void expectInputs(const char *key, std::vector<std::string> want) {
    std::vector<std::string> got;
    const bool ok = detailInputs(key, &got);
    if (!ok || got != want) {
        std::printf("FAIL inputs of %s:", key);
        for (const auto &k : got) std::printf(" %s", k.c_str());
        std::printf("\n");
        ++g_failures;
    }
}

int main() {
    Snapshot s;
    // cpu / gpu: percent and temperature
    s.set("cpu.total", 12.4);
    s.set("cpu.temp", 54.5);
    expect(s, "cpu.detail", "12% 55°C");
    s.set("matrix.cpu.total", 99.6);
    expect(s, "matrix.cpu.detail", "100%");
    s.set("gpu.util", 3.0);
    s.set("gpu.temp", 41.0);
    expect(s, "gpu.detail", "3% 41°C");
    s.set("h.gpu.temp", 38.2);  // temperature only (hwmon, no utilisation)
    expect(s, "h.gpu.detail", "38°C");
    s.set("gpu.1.util", 50.0);
    expect(s, "gpu.1.detail", "50%");
    s.set("nogpu.gpu.util", 0.0);
    s.set("nogpu.gpu.present", false);
    expect(s, "nogpu.gpu.detail", "N/A");
    expect(s, "nogpu.gpu.mem_detail", "N/A");

    // a suspended GPU is "off", whatever stale or zero numbers come with it; awake it is not
    s.set("rtd3.gpu.present", true);
    s.set("rtd3.gpu.suspended", true);
    s.set("rtd3.gpu.util", 0.0);
    expect(s, "rtd3.gpu.detail", "off");
    expect(s, "rtd3.gpu.mem_detail", "off");
    expect(s, "rtd3.gpu.power_detail", "off");
    s.set("rtd3.gpu.suspended", false);
    expect(s, "rtd3.gpu.detail", "0%");

    // load and CPU clock
    s.set("load.1m", 0.594);
    expect(s, "load.detail", "0.59");
    s.set("cpu.freq_hz", 4.2e9);
    expect(s, "load.detail", "0.59 4.2G");

    // memory: one decimal on totals under 2 GiB
    s.set("mem.used_gb", 3.21);
    s.set("mem.total_gb", 15.6);
    expect(s, "mem.detail", "3.2/16G");
    s.set("pi.mem.used_gb", 0.42);
    s.set("pi.mem.total_gb", 1.84);
    expect(s, "pi.mem.detail", "0.4/1.8G");

    // swap: MiB under 1 GiB, "0G" without swap
    s.set("swap.used_gb", 0.25);
    s.set("swap.total_gb", 0.5);
    expect(s, "swap.detail", "256/512M");
    s.set("a.swap.used_gb", 0.3);
    s.set("a.swap.total_gb", 1.5);
    expect(s, "a.swap.detail", "0.3/1.5G");
    s.set("b.swap.used_gb", 1.0);
    s.set("b.swap.total_gb", 32.0);
    expect(s, "b.swap.detail", "1.0/32G");
    s.set("c.swap.total_gb", 0.0);
    expect(s, "c.swap.detail", "0G");

    // disks: T from 1000 GiB, no decimals from 100 GiB
    s.set("disk.used_gb", 152.4);
    s.set("disk.total_gb", 450.2);
    expect(s, "disk.detail", "152/450G");
    s.set("n.disk./volume1.used_gb", 1640.0);
    s.set("n.disk./volume1.total_gb", 14848.0);
    expect(s, "n.disk./volume1.detail", "1.6/14.5T");
    s.set("disk.md127.used_gb", 21.5);
    s.set("disk.md127.total_gb", 58.0);
    expect(s, "disk.md127.detail", "21.5/58G");
    s.set("disk.sdb.used_gb", 1.25);
    s.set("disk.sdb.total_gb", 7.5);
    expect(s, "disk.sdb.detail", "1.2/7.5G");

    // gpu memory and power
    s.set("gpu.mem_used_gb", 5.07);
    s.set("gpu.mem_total_gb", 11.99);
    expect(s, "gpu.mem_detail", "5.1/12G");
    s.set("gpu.0.power_w", 180.4);
    s.set("gpu.0.power_limit_w", 320.0);
    expect(s, "gpu.0.power_detail", "180/320W");
    s.set("gpu.power_w", 25.0);
    expect(s, "gpu.power_detail", "25W");

    // uptime and drive temperature
    s.set("sys.uptime_s", 3.0 * 86400 + 22 * 3600 + 59);
    expect(s, "sys.uptime", "3d22h");
    s.set("x.sys.uptime_s", 19.0 * 3600 + 32 * 60 + 10);
    expect(s, "x.sys.uptime", "19h32m");
    s.set("y.sys.uptime_s", 59.0 * 60);
    expect(s, "y.sys.uptime", "59m");
    s.set("drives.temp_max", 36.4);
    expect(s, "drives.temp_detail", "36°C");

    // not a detail line, or its numbers are missing
    expect(s, "cpu.total", nullptr);
    expect(s, "health.md", nullptr);  // no numbers yet
    s.set("nas.health.md_active", 4.0);
    s.set("nas.health.md_required", 5.0);
    expect(s, "nas.health.md", "4/5");
    expect(s, "nas.health.md_ok", nullptr);
    expect(s, "nohost.mem.detail", nullptr);
    expect(s, "xmem.detail", nullptr);
    expect(s, "gpux.detail", nullptr);

    // the keys an exporter must keep for each line
    expectInputs("load.detail", {"load.1m", "cpu.freq_hz"});
    expectInputs("mem.detail", {"mem.used_gb", "mem.total_gb"});
    expectInputs("disk./volume1.detail", {"disk./volume1.used_gb", "disk./volume1.total_gb"});
    expectInputs("gpu.0.power_detail", {"gpu.0.power_w", "gpu.0.power_limit_w", "gpu.0.suspended"});
    expectInputs("cpu.detail", {"cpu.total", "cpu.temp", "cpu.present"});
    expectInputs("gpu.detail", {"gpu.util", "gpu.temp", "gpu.present", "gpu.suspended"});
    expectInputs("sys.uptime", {"sys.uptime_s"});
    expectInputs("health.md", {"health.md_active", "health.md_required"});
    if (detailInputs("health.md_ok") || detailInputs("cpu.total")) {
        std::printf("FAIL health.md_ok / cpu.total are not detail lines\n");
        ++g_failures;
    }

    if (g_failures == 0) std::printf("detail_format: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
