#!/usr/bin/env python3
"""Time node_exporter scrapes exactly as yad requests them (same collect[] filter, gzip).

Usage: tools/scrape_timing.py apps/esp32_viewe_8048w550/main/dashboard.json [-n 5]

Per host prints: HTTP status, connect / TTFB / total ms, gzip + raw bytes, and the slowest
host-side collectors (node_scrape_collector_duration_seconds). If TTFB here is small but the
ESP's [timing] ttfb is large, the delay is Wi-Fi / the ESP, not the host.
"""
import argparse, gzip, json, socket, sys, time
from urllib.parse import urlsplit

def collect_suffix(cfg, name, is_default_fallback):
    need = set()
    for page in cfg.get("pages", []):
        for row in page.get("rows", []):
            for col in row.get("columns", []):
                ct = str(col.get("card_type", "")).strip().lower()
                if ct not in ("btop_bar", "net_activity", "ha_binary", "sensor_dot"):
                    continue
                p = col.get("card_params", {}) or {}
                if ct in ("ha_binary", "sensor_dot") and not ("node_exporter" in p or "source_host" in p or p.get("source")):
                    continue
                host = str(p.get("node_exporter", p.get("source_host", ""))).strip().lower()
                if host and host != "local":
                    if host != name.lower():
                        continue
                elif not (is_default_fallback or name.lower() == "default"):
                    continue
                s = str(p.get("source", "")).lower(); d = str(p.get("detail_source", "")).lower()
                if ct == "net_activity":
                    need |= {"netdev", "netclass"}
                elif ct == "btop_bar":
                    pre = lambda x: s.startswith(x) or d.startswith(x)
                    if pre("cpu."): need |= {"cpu", "hwmon"}
                    if pre("load."): need |= {"loadavg", "cpu", "cpufreq"}
                    if pre("mem.") or pre("swap."): need.add("meminfo")
                    if pre("disk."): need.add("filesystem")
                    if pre("gpu."): need |= {"textfile", "hwmon"}
                else:
                    if s.startswith("health.volt"): need.add("hwmon")
                    if s.startswith("health.btrfs"): need.add("btrfs")
                    if s.startswith("health.systemd"): need.add("systemd")
    if not need:
        need = {"cpu", "meminfo", "hwmon", "netdev", "netclass", "textfile"}
    order = ["cpu", "cpufreq", "loadavg", "meminfo", "filesystem", "hwmon", "netdev", "netclass", "textfile", "btrfs", "systemd"]
    return "?" + "&".join("collect[]=" + c for c in order if c in need)

def scrape(url, timeout=6.0):
    u = urlsplit(url)
    host, port = u.hostname, u.port or 80
    path = (u.path or "/") + ("?" + u.query if u.query else "")
    t0 = time.monotonic()
    sock = socket.create_connection((host, port), timeout=timeout)
    t_conn = time.monotonic()
    sock.sendall(f"GET {path} HTTP/1.1\r\nHost: {host}\r\nAccept-Encoding: gzip\r\nConnection: close\r\n\r\n".encode())
    first = sock.recv(65536)
    t_first = time.monotonic()
    chunks = [first]
    while True:
        b = sock.recv(65536)
        if not b: break
        chunks.append(b)
    t_done = time.monotonic()
    sock.close()
    raw = b"".join(chunks)
    head, _, body = raw.partition(b"\r\n\r\n")
    hl = head.decode("latin1").lower()
    status = int(head.split(b" ", 2)[1])
    if "transfer-encoding: chunked" in hl:
        out, rest = b"", body
        while rest:
            ln, _, rest = rest.partition(b"\r\n")
            n = int(ln.split(b";")[0] or b"0", 16)
            if n == 0: break
            out += rest[:n]; rest = rest[n + 2:]
        body = out
    wire = len(raw)
    if "content-encoding: gzip" in hl:
        body = gzip.decompress(body)
    return dict(status=status, conn=(t_conn - t0) * 1e3, ttfb=(t_first - t_conn) * 1e3,
                total=(t_done - t0) * 1e3, wire=wire, raw=len(body), text=body.decode("utf-8", "replace"))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("config")
    ap.add_argument("-n", type=int, default=5, help="scrapes per host")
    a = ap.parse_args()
    cfg = json.load(open(a.config))
    exps = cfg.get("node_exporters", {})
    for i, (name, t) in enumerate(exps.items()):
        for url in t.get("urls", []):
            full = url + collect_suffix(cfg, name, i == 0) if url.endswith("/metrics") else url
            print(f"\n== {name}  {full}")
            for k in range(a.n):
                try:
                    r = scrape(full)
                except Exception as e:
                    print(f"  #{k+1} ERROR {e}"); continue
                line = (f"  #{k+1} http={r['status']} conn={r['conn']:.0f} ttfb={r['ttfb']:.0f} "
                        f"total={r['total']:.0f} ms  wire={r['wire']}B raw={r['raw']}B")
                if r["status"] != 200:
                    line += "  body: " + r["text"].strip()[:160]
                print(line)
                if k == a.n - 1 and r["status"] == 200:
                    cols = []
                    for l in r["text"].splitlines():
                        if l.startswith("node_scrape_collector_duration_seconds{"):
                            c = l.split('collector="', 1)[1].split('"', 1)[0]
                            cols.append((float(l.rsplit(" ", 1)[1]) * 1e3, c))
                    cols.sort(reverse=True)
                    print("     slowest collectors: " + ", ".join(f"{c}={ms:.0f}ms" for ms, c in cols[:5]))
            try:
                rf = scrape(url)
                print(f"  (unfiltered /metrics for comparison: wire={rf['wire']}B raw={rf['raw']}B total={rf['total']:.0f} ms)")
            except Exception as e:
                print(f"  (unfiltered fetch failed: {e})")

if __name__ == "__main__":
    main()
