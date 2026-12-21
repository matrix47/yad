#include "yad/exporter_poller.hpp"

#include <algorithm>
#include <cstdio>

namespace yad {

namespace {

// node_exporter: with no successful poll for this long, and two failed polls in a row, the
// exporter's values are removed so its cards show "--" instead of frozen numbers. A slow exporter's
// last success is always this old when a poll fails, so one late scrape alone isn't an outage.
// Failed polls retry after 0.5 s, doubling up to 30 s.
constexpr uint64_t kExporterStaleAfterMs = 30000;
// Per-scrape deadlines: at least this, or half the host's poll_ms (capped) for slow exporters.
constexpr uint64_t kExporterTimeoutMs = 3500;
constexpr uint64_t kExporterFirstOrTlsTimeoutMs = 5500;  // first poll (connect, warm-up) and TLS
constexpr uint64_t kExporterTimeoutMaxMs = 15000;
constexpr uint64_t kExporterRetryMinMs = 500;
constexpr uint64_t kExporterRetryMaxMs = 30000;

std::string trimLower(std::string_view sv) {
    std::string s(sv);
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    s = s.substr(a, b - a);
    for (char &ch : s) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return s;
}

// The host a card reads from ("node_exporter", else "source_host"), trimmed, as written (compare it
// with equalsNoCase); "" or "local" for this machine.
std::string_view columnHost(const ColumnConfig &col) {
    const ParamMap &p = col.cardParams;
    return trimView(p.contains("node_exporter") ? p.getText("node_exporter") : p.getText("source_host"));
}

// A card's reference to an exporter ("nas", or "" / "local" for the unprefixed keys) names this one.
// Unprefixed keys come from the default exporter, or the fallback for a board without local sensors.
bool exporterRefMatches(std::string_view ref,
                        std::string_view exporterName,
                        bool isDefaultFallback,
                        bool hasLocalSys) {
    const std::string_view name = trimView(exporterName);
    if (!ref.empty() && !equalsNoCase(ref, "local")) return equalsNoCase(ref, name);
    return isDefaultFallback || (!hasLocalSys && equalsNoCase(name, "default"));
}

// Runs for every card on a page switch: compares in place.
bool columnTargetsExporter(const ColumnConfig &col,
                           std::string_view exporterName,
                           bool isDefaultFallback,
                           bool hasLocalSys) {
    const std::string_view ct = trimView(col.cardType);
    const bool haCard = equalsNoCase(ct, "ha_binary") || equalsNoCase(ct, "sensor_dot");
    if (!haCard && !equalsNoCase(ct, "btop_bar") && !equalsNoCase(ct, "net_activity") &&
        !equalsNoCase(ct, "disk_activity") && !equalsNoCase(ct, "host_pie")) {
        return false;
    }
    const ParamMap &p = col.cardParams;
    if (haCard && !p.contains("node_exporter") && !p.contains("source_host") && p.getText("source").empty()) {
        return false;
    }
    return exporterRefMatches(columnHost(col), exporterName, isDefaultFallback, hasLocalSys);
}

// The exporter a cpu card reads its temperature from ("temp_exporter"), trimmed; "" for its own.
std::string_view columnTempExporter(const ColumnConfig &col) {
    if (!equalsNoCase(trimView(col.cardType), "btop_bar")) return {};
    return trimView(col.cardParams.getText("temp_exporter"));
}

// The exporter a host_pie card reads its health checks from ("health_exporter"), trimmed; "" for its own.
std::string_view columnHealthExporter(const ColumnConfig &col) {
    if (!equalsNoCase(trimView(col.cardType), "host_pie")) return {};
    return trimView(col.cardParams.getText("health_exporter"));
}

// A host_pie card takes its health checks from this exporter by "health_exporter" ("local" included).
bool columnHealthHere(const ColumnConfig &col,
                      std::string_view exporterName,
                      bool isDefaultFallback,
                      bool hasLocalSys) {
    const std::string_view healthEx = columnHealthExporter(col);
    return !healthEx.empty() && exporterRefMatches(healthEx, exporterName, isDefaultFallback, hasLocalSys);
}

// A card polls this exporter: its own, or the one it takes its temperature / health checks from.
bool columnUsesExporter(const ColumnConfig &col,
                        std::string_view exporterName,
                        bool isDefaultFallback,
                        bool hasLocalSys) {
    const std::string_view name = trimView(exporterName);
    const std::string_view tempEx = columnTempExporter(col);
    if (!tempEx.empty() && equalsNoCase(tempEx, name)) return true;
    if (columnHealthHere(col, exporterName, isDefaultFallback, hasLocalSys)) return true;
    return columnTargetsExporter(col, exporterName, isDefaultFallback, hasLocalSys);
}

}  // namespace

std::string buildCollectSuffix(const DashboardConfig &cfg,
                               const std::string &exporterName,
                               bool isDefaultFallback,
                               bool hasLocalSys) {
    bool needCpu = false;
    bool needCpuFreq = false;
    bool needLoad = false;
    bool needMem = false;
    bool needFs = false;
    bool needDiskInfo = false;
    bool needHwmon = false;
    bool needNet = false;
    bool needNetstat = false;  // net.ip.*: IP-level byte counters
    bool needTextfile = false;
    bool needBtrfs = false;
    bool needSystemd = false;
    bool needUptime = false;  // sys.uptime: node_boot_time_seconds (stat) + node_time_seconds (time)
    bool needMd = false;      // health.md*: mdadm

    for (const auto &page : cfg.pages) {
        for (const auto &row : page.rows) {
            for (const auto &col : row.columns) {
                const std::string_view tempEx = columnTempExporter(col);
                const bool tempHere = !tempEx.empty() && equalsNoCase(tempEx, trimView(exporterName));
                const std::string_view healthEx = columnHealthExporter(col);
                const bool healthHere = columnHealthHere(col, exporterName, isDefaultFallback, hasLocalSys);
                auto applyHealthChecks = [&](const ParamMap &p) {
                    const std::string checks = trimLower(p.getString("health_checks", "systemd,btrfs,md,volt"));
                    forEachSplit(checks, ",+", [&](std::string_view item) {
                        if (item == "systemd") needSystemd = true;
                        else if (item == "btrfs") needBtrfs = true;
                        else if (item == "md" || item == "mdadm") needMd = true;
                        else if (item == "volt" || item == "hwmon") needHwmon = true;
                    });
                };
                if (!columnTargetsExporter(col, exporterName, isDefaultFallback, hasLocalSys)) {
                    // Only its temperature / health checks come from here.
                    if (tempHere) needHwmon = true;
                    if (healthHere) applyHealthChecks(col.cardParams);
                    continue;
                }
                const std::string ct = trimLower(col.cardType);
                if (ct == "net_activity") {
                    needNet = true;
                    const std::string spec = trimLower(col.cardParams.getString("iface", "eth0"));
                    forEachSplit(spec, "+,", [&](std::string_view item) {
                        if (item == "ip") needNetstat = true;
                    });
                } else if (ct == "disk_activity") {
                    needDiskInfo = true;  // diskstats: byte counters + node_disk_info serial/rotational
                } else if (ct == "host_pie") {
                    needCpu = true;
                    needMem = true;
                    needDiskInfo = true;
                    needNet = true;
                    needTextfile = true;
                    if (healthEx.empty() || healthHere) applyHealthChecks(col.cardParams);
                } else if (ct == "btop_bar") {
                    const std::string s = trimLower(col.cardParams.getString("source"));
                    const std::string d = trimLower(col.cardParams.getString("detail_source"));
                    if (s.rfind("cpu.", 0) == 0 || d.rfind("cpu.", 0) == 0) {
                        needCpu = true;
                        if (tempEx.empty() || tempHere) needHwmon = true;  // the temperature
                    }
                    if (s.rfind("load.", 0) == 0 || d.rfind("load.", 0) == 0) {
                        needLoad = true;
                        needCpu = true;
                        needCpuFreq = true;
                    }
                    if (s.rfind("mem.", 0) == 0 || s.rfind("swap.", 0) == 0 ||
                        d.rfind("mem.", 0) == 0 || d.rfind("swap.", 0) == 0) {
                        needMem = true;
                    }
                    if (s.rfind("disk.", 0) == 0 || d.rfind("disk.", 0) == 0) {
                        needFs = true;
                        // disk.<serial>.* needs node_disk_info (diskstats) to map serial -> device
                        auto perDisk = [](const std::string &k) {
                            return k.rfind("disk.", 0) == 0 && k.find('.', 5) != std::string::npos;
                        };
                        if (perDisk(s) || perDisk(d)) needDiskInfo = true;
                    }
                    if (s.rfind("gpu.", 0) == 0 || d.rfind("gpu.", 0) == 0) {
                        needTextfile = true;
                        needHwmon = true;
                    }
                    if (s.rfind("sys.", 0) == 0 || d.rfind("sys.", 0) == 0) needUptime = true;
                    if (s.rfind("health.md", 0) == 0 || d.rfind("health.md", 0) == 0) needMd = true;
                    if (s.rfind("drives.", 0) == 0 || d.rfind("drives.", 0) == 0) needHwmon = true;
                } else if (ct == "ha_binary" || ct == "sensor_dot") {
                    const std::string s = trimLower(col.cardParams.getString("source"));
                    if (s.rfind("health.volt", 0) == 0) needHwmon = true;
                    if (s.rfind("health.btrfs", 0) == 0) needBtrfs = true;
                    if (s.rfind("health.systemd", 0) == 0) needSystemd = true;
                    if (s.rfind("health.md", 0) == 0) needMd = true;
                    // disk.<dev>.spinning: drive power state from a textfile metric
                    if (s.rfind("disk.", 0) == 0 && s.size() > 9 && s.compare(s.size() - 9, 9, ".spinning") == 0) {
                        needTextfile = true;
                    }
                }
            }
        }
    }

    if (!needCpu && !needCpuFreq && !needLoad && !needMem && !needFs && !needDiskInfo &&
        !needHwmon && !needNet && !needTextfile && !needBtrfs && !needSystemd && !needUptime && !needMd) {
        needCpu = needMem = needHwmon = needNet = needTextfile = true;
    }

    std::string qs = "?";
    auto add = [&](const char *name) {
        if (qs.size() > 1) qs += "&";
        qs += "collect[]=";
        qs += name;
    };
    if (needCpu) add("cpu");
    if (needCpuFreq) add("cpufreq");
    if (needLoad) add("loadavg");
    if (needMem) add("meminfo");
    if (needFs) add("filesystem");
    if (needDiskInfo) add("diskstats");
    if (needHwmon) add("hwmon");
    if (needNet) {
        add("netdev");
        add("netclass");
    }
    if (needNetstat) add("netstat");
    if (needTextfile) add("textfile");
    if (needBtrfs) add("btrfs");
    if (needSystemd) add("systemd");
    if (needUptime) {
        add("stat");
        add("time");
    }
    if (needMd) add("mdadm");
    return qs;
}

namespace {

// The disk spec of a card that sums disks ("disk": "/+/mnt/data", "source": "disk.a+b.used_pct"),
// with the host prefix `pfx` removed; empty for any other card.
std::string diskSumSpec(const ColumnConfig &col, const std::string &pfx) {
    const std::string ct = trimLower(col.cardType);
    const ParamMap &p = col.cardParams;
    std::string spec;
    if (ct == "disk_activity") {
        spec = p.getString("disk", "auto");
    } else if (ct == "btop_bar") {
        std::string src = p.getString("source");
        if (!pfx.empty() && src.compare(0, pfx.size(), pfx) == 0) src.erase(0, pfx.size());
        const size_t lastDot = src.find_last_of('.');
        if (src.compare(0, 5, "disk.") == 0 && lastDot != std::string::npos && lastDot > 5) spec = src.substr(5, lastDot - 5);
    }
    return spec.find_first_of("+,") != std::string::npos ? spec : std::string();
}

// Every distinct disk sum among the columns `forProvider` accepts.
template <typename Pred>
std::vector<DiskSum> collectDiskSums(const DashboardConfig &cfg, const std::string &pfx, Pred forProvider) {
    std::vector<DiskSum> sums;
    for (const auto &page : cfg.pages) {
        for (const auto &row : page.rows) {
            for (const auto &col : row.columns) {
                if (!forProvider(col)) continue;
                DiskSum sum;
                if (!parseDiskSum(diskSumSpec(col, pfx), sum)) continue;
                const bool known = std::any_of(sums.begin(), sums.end(), [&](const DiskSum &s) { return s.name == sum.name; });
                if (!known) sums.push_back(std::move(sum));
            }
        }
    }
    return sums;
}

}  // namespace

ExporterPoller::~ExporterPoller() { close(); }

void ExporterPoller::close() {
    for (auto &ex : jobs_) {
        if (ex->stream) ex->stream->close();
        if (ex->keepAliveStream) ex->keepAliveStream->close();
    }
}

void ExporterPoller::configure(IPlatform &platform,
                               StreamPool &streams,
                               const DashboardConfig &cfg,
                               const std::shared_ptr<const KeyTable> &keys,
                               ILocalSysProvider *localSys,
                               int currentPage,
                               bool suspended) {
    for (auto &ex : jobs_) {
        streams.put(ex->stream);
        streams.put(ex->keepAliveStream);
    }
    jobs_.clear();
    for (auto &slot : slots_) {
        if (slot) slot->inUse = false;
    }

    if (localSys) {
        localSys->setDiskSums(collectDiskSums(cfg, std::string(), [](const ColumnConfig &col) {
            const std::string_view host = columnHost(col);
            return host.empty() || equalsNoCase(host, "local");
        }));
    }

    // Room made now, in the slots scrapes share: the longest request and the gzip inflater.
    size_t longestRequest = 0;
    std::string scratchReq;
    const bool hasLocalSys = (localSys != nullptr);
    for (size_t i = 0; i < cfg.nodeExporters.size(); ++i) {
        const auto &t = cfg.nodeExporters[i];
        if (t.urls.empty()) continue;
        auto job = std::make_unique<ExporterJob>();
        job->target = t;
        const bool isDefaultFallback = (!hasLocalSys && i == 0);
        const std::string collectQs = buildCollectSuffix(cfg, t.name, isDefaultFallback, hasLocalSys);
        job->parsedUrls.reserve(t.urls.size());
        job->parsedFilteredUrls.reserve(t.urls.size());
        for (const auto &u : t.urls) {
            const ParsedUrl &pu = job->parsedUrls.emplace_back(ParsedUrl::parse(u, false));
            ParsedUrl &fu = job->parsedFilteredUrls.emplace_back(pu);
            if (t.collectFilter && pu.valid && pu.path.find('?') == std::string::npos &&
                (pu.path == "/metrics" ||
                 (pu.path.size() >= 8 && pu.path.compare(pu.path.size() - 8, 8, "/metrics") == 0))) {
                fu.path += collectQs;
            }
        }
        job->useFiltered = t.collectFilter;
        for (const auto *list : {&job->parsedUrls, &job->parsedFilteredUrls}) {
            for (const auto &pu : *list) {
                scratchReq.clear();
                appendHttpRequest(scratchReq, "GET", pu, platform.preferScrapeGzip(), true);
                longestRequest = std::max(longestRequest, scratchReq.size());
            }
        }
        job->parser.reserve(6, 8);  // the host's counters
        const std::string pfx = (t.name.empty() || t.name == "default") ? std::string() : (t.name + ".");
        job->parser.setPrefix(pfx);
        // Its results: the keys under its prefix, or every key for an exporter that also writes
        // unprefixed keys (the default one, or the fallback for a board without local sensors).
        job->staged.useKeys((pfx.empty() || isDefaultFallback) ? keys : keySubset(keys, pfx));
        job->parser.setFallbackCpuFreqHz(t.cpuFreqGhz * 1e9);
        job->parser.setLoadBaseline(t.loadBaseline);
        job->parser.setSystemdIgnore(t.systemdIgnore);
        job->diskSums = collectDiskSums(cfg, pfx, [&](const ColumnConfig &col) {
            return columnTargetsExporter(col, t.name, isDefaultFallback, hasLocalSys);
        });
        job->parser.setDiskSums(job->diskSums);
        jobs_.push_back(std::move(job));
    }
    for (auto &slot : slots_) {
        if (jobs_.empty()) {
            slot.reset();
            continue;
        }
        if (!slot) {
            slot = std::make_unique<ScrapeSlot>();
            if (platform.preferScrapeGzip()) slot->http.prepareGzip(platform.gzipBufferReserve());
        }
        if (slot->txPending.capacity() < longestRequest) slot->txPending.reserve(longestRequest);
    }
    updatePageUsage(streams, cfg, currentPage, suspended, hasLocalSys, platform.nowMs());
}

ExporterPoller::ScrapeSlot *ExporterPoller::takeSlot() {
    for (auto &slot : slots_) {
        if (slot && !slot->inUse) {
            slot->inUse = true;
            return slot.get();
        }
    }
    return nullptr;  // kMaxConcurrentScrapes in flight
}

void ExporterPoller::endScrape(ExporterJob &ex) {
    ex.parser.releaseScratch();
    if (ex.slot) ex.slot->inUse = false;
    ex.slot = nullptr;
}

void ExporterPoller::updatePageUsage(StreamPool &streams,
                                     const DashboardConfig &cfg,
                                     int currentPage,
                                     bool suspended,
                                     bool hasLocalSys,
                                     uint64_t nowMs) {
    if (cfg.pages.empty()) return;
    const int idx = std::clamp(currentPage, 0, static_cast<int>(cfg.pages.size()) - 1);
    const PageConfig &page = cfg.pages[idx];

    pageFrameSeq_ = 0;
    int slot = 0;
    for (size_t i = 0; i < jobs_.size(); ++i) {
        ExporterJob &ex = *jobs_[i];
        const bool isDefaultFallback = (!hasLocalSys && i == 0);
        bool used = false;
        // Suspended: no page is on screen, so no exporter is in use.
        for (const auto &row : suspended ? Span<RowConfig>() : page.rows) {
            for (const auto &col : row.columns) {
                if (columnUsesExporter(col, ex.target.name, isDefaultFallback, hasLocalSys)) {
                    used = true;
                    break;
                }
            }
            if (used) break;
        }
        if (used) {
            ex.activeSlot = slot++;
            if (!ex.usedOnCurrentPage && !ex.active) {
                ex.scheduled = true;
                ex.scheduledAtMs = nowMs;
            }
        } else {
            ex.scheduled = false;
            ex.hasPendingResult = false;  // drop stale staged data from the page we left
            if (ex.usedOnCurrentPage || ex.hasWarmedDelta) {
                // Forget this host's counters: coming back re-runs the baseline + quick delta poll,
                // so rates are live again within ~0.5 s. (A scrape's tables are shared by the
                // hosts, so a host keeps little: its counters and room for a request.)
                ex.parser.forgetHistory();
                ex.hasWarmedDelta = false;
            }
            if (ex.active) {
                if (ex.stream) {
                    streams.put(ex.stream);
                }
                endScrape(ex);
                ex.active = false;
                ex.reusedKeepAlive = false;
            }
            if (ex.keepAliveStream) {
                streams.put(ex.keepAliveStream);
                ex.keepAliveUrl = nullptr;
            }
        }
        ex.usedOnCurrentPage = used;
    }
}

ExporterDiag ExporterPoller::diagnostics(size_t index) const {
    const ExporterJob &ex = *jobs_[index];
    ExporterDiag d;
    d.name = ex.target.name.c_str();
    d.activeOnPage = ex.usedOnCurrentPage;
    d.lastDurationMs = ex.lastDurationMs;
    d.maxDurationMs = ex.maxDurationMs;
    d.lastParseMs = ex.lastParseMs;
    d.lastBytes = ex.lastBytes;
    d.pollCount = ex.pollCount;
    d.failCount = ex.failCount;
    d.lastCompleteMs = ex.lastCompleteMs;
    d.lastError = ex.lastError.c_str();
    d.lastConnectMs = ex.lastConnectMs;
    d.lastTtfbMs = ex.lastTtfbMs;
    d.lastBodyMs = ex.lastBodyMs;
    d.serverMs = ex.lastServerMs;
    d.slowCollector = ex.lastSlowCollector.c_str();
    d.reusedKeepAlive = ex.lastReused;
    d.filtered = ex.useFiltered;
    d.kaAbortCount = ex.kaAbortCount;
    d.slowPollCount = ex.slowPollCount;
    d.lastSlowPoll = ex.lastSlowPoll.c_str();
    return d;
}

void ExporterPoller::step(IPlatform &platform,
                          StreamPool &streams,
                          int refreshMs,
                          bool hasLocalSys,
                          Snapshot &snapshot) {
    auto finalizePollIfDone = [&](size_t idx, ExporterJob &ex, const std::vector<ParsedUrl> &urls) -> bool {
        if (ex.stream || ex.urlIndex < urls.size()) return false;
        const uint64_t doneMs = platform.nowMs();
        ex.active = false;
        const uint32_t durMs = (doneMs >= ex.lastStartMs)
                                   ? static_cast<uint32_t>(doneMs - ex.lastStartMs)
                                   : 0u;
        ex.lastDurationMs = durMs;
        ex.lastParseMs = ex.curParseMs;
        ex.lastBytes = ex.slot->http.wireBytesReceived() > 0 ? ex.slot->http.wireBytesReceived() : ex.curBytes;
        ex.lastCompleteMs = doneMs;
        ex.lastReused = (ex.connStartMs == 0);
        ex.lastConnectMs = (ex.connStartMs > 0 && ex.connOpenMs >= ex.connStartMs)
                               ? static_cast<uint32_t>(ex.connOpenMs - ex.connStartMs) : 0u;
        ex.lastTtfbMs = (ex.reqSentMs > 0 && ex.firstByteMs >= ex.reqSentMs)
                            ? static_cast<uint32_t>(ex.firstByteMs - ex.reqSentMs) : 0u;
        ex.lastBodyMs = (ex.firstByteMs > 0 && doneMs >= ex.firstByteMs)
                            ? static_cast<uint32_t>(doneMs - ex.firstByteMs) : 0u;
        if (ex.anySuccess) {
            ex.lastError.clear();
            ex.failStreak = 0;
            ex.lastSuccessMs = doneMs;
            ex.staleCleared = false;
            if (durMs > ex.maxDurationMs) ex.maxDurationMs = durMs;
            if (!ex.hasWarmedDelta) {
                // First baseline sample: commit static metrics & counter baseline immediately,
                // and chain one quick +350 ms delta poll so Frame #2 has live CPU% and Net rates!
                const bool defaultFallback = (!hasLocalSys && idx == 0);
                ex.staged.clear();
                ex.parser.endPoll(doneMs / 1000.0, ex.staged, defaultFallback);  // filtered like every poll
                snapshot.mergeFrom(ex.staged);  // kept: the keys to erase if the host goes stale
                ex.hasWarmedDelta = true;
                ++ex.pollCount;
                ex.scheduled = true;
                ex.scheduledAtMs = doneMs + uint64_t{350};
            } else {
                // Pipelined: parse into a private staged snapshot (rates use the real completion
                // timestamp), then immediately queue the next fetch. commitFrame() publishes the newest
                // staged result on every 2 s step frame, so network latency never has to fit the frame window.
                const bool defaultFallback = (!hasLocalSys && idx == 0);
                ex.staged.clear();
                ex.parser.endPoll(doneMs / 1000.0, ex.staged, defaultFallback);
                ex.hasPendingResult = true;
                ex.pendingResultMs = doneMs;
                if (ex.usedOnCurrentPage) {
                    const uint64_t pollMs = static_cast<uint64_t>(std::max(refreshMs, ex.target.pollMs));
                    const uint64_t period = (pollMs * 4) / 5;  // 1600 ms for 2 s cards: >=1 fresh result per window
                    ex.scheduled = true;
                    ex.scheduledAtMs = std::max(ex.lastStartMs + period, doneMs + uint64_t{20});
                }
            }
            const double srvMs = ex.parser.serverSlowestMs();
            ex.lastServerMs = (srvMs >= 0.0) ? static_cast<int32_t>(srvMs + 0.5) : -1;
            ex.lastSlowCollector = ex.parser.serverSlowestCollector();
        }
        // Keep the breakdown of slow polls: a fast follow-up poll overwrites the "last" numbers before
        // the next frame, so without this the poll that actually missed a window is never visible.
        constexpr uint32_t kSlowPollMs = 700;
        if (durMs >= kSlowPollMs) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "total=%u conn=%u%s ttfb=%u srv=%d body=%u ms %uB %s%s",
                          static_cast<unsigned>(durMs), static_cast<unsigned>(ex.lastConnectMs),
                          ex.lastReused ? "(ka)" : "", static_cast<unsigned>(ex.lastTtfbMs),
                          static_cast<int>(ex.anySuccess ? ex.lastServerMs : -1),
                          static_cast<unsigned>(ex.lastBodyMs), static_cast<unsigned>(ex.lastBytes),
                          ex.anySuccess ? "ok" : "FAIL ", ex.anySuccess ? "" : ex.lastError.c_str());
            ex.lastSlowPoll = buf;
            ++ex.slowPollCount;
        }
        if (!ex.anySuccess) {
            ++ex.failCount;
            ++ex.failStreak;
            // Stale values: drop everything this exporter published (the last poll's staged keys,
            // which include unprefixed fallback copies, plus its prefix) so cards show "--".
            if (!ex.staleCleared && ex.lastSuccessMs != 0 && ex.failStreak >= 2 &&
                doneMs - ex.lastSuccessMs >= kExporterStaleAfterMs) {
                snapshot.eraseKeysOf(ex.staged);
                if (!ex.parser.prefix().empty()) snapshot.erasePrefix(ex.parser.prefix());
                ex.staged.clear();
                ex.hasPendingResult = false;
                ex.staleCleared = true;
            }
            // Retry soon after a single miss, then back off so a host that's down for good costs
            // one attempt every 30 s instead of one every few seconds.
            if (ex.usedOnCurrentPage) {
                const uint32_t shift = std::min<uint32_t>(ex.failStreak - 1, 6);
                ex.scheduled = true;
                ex.scheduledAtMs = doneMs + std::min(kExporterRetryMaxMs, kExporterRetryMinMs << shift);
            }
        }
        endScrape(ex);
        return true;
    };

    int activeCount = 0;
    for (const auto &e : jobs_) {
        if (e->active) ++activeCount;
    }

    for (size_t i = 0; i < jobs_.size(); ++i) {
        const uint64_t iterNowMs = platform.nowMs();
        ExporterJob &ex = *jobs_[i];
        if (!ex.active) {
            if (!ex.usedOnCurrentPage || !ex.scheduled) continue;
            if (iterNowMs < ex.scheduledAtMs || activeCount >= kMaxConcurrentScrapes) continue;
            ex.slot = takeSlot();
            if (!ex.slot) continue;
            ex.scheduled = false;
            ex.active = true;
            ++activeCount;
            ex.anySuccess = false;
            ex.urlIndex = 0;
            ex.curBytes = 0;
            ex.curParseMs = 0;
            ex.lastStartMs = iterNowMs;
            ex.parser.beginPoll(&ex.slot->tables);
            streams.put(ex.stream);
        }

        const auto &urls = ex.useFiltered ? ex.parsedFilteredUrls : ex.parsedUrls;
        // After a response: on to the next URL, or, when the server refused the filtered request
        // (old node_exporter: 400 on collect[]), all URLs again unfiltered from the first.
        const auto nextUrl = [&](int code) {
            if (ex.useFiltered && code == 400) {
                ex.useFiltered = false;
                ex.urlIndex = 0;
                ex.anySuccess = false;
                ex.curBytes = 0;
                ex.parser.beginPoll();
            } else {
                ++ex.urlIndex;
            }
        };
        // A response ended (fromEof: the server closed the connection): its outcome, the
        // connection kept for the next poll where it can be, then the next URL.
        const auto finishResponse = [&](bool fromEof) {
            const HttpResponseParser &http = ex.slot->http;
            const bool done = http.state() == HttpResponseParser::State::Done;
            const int code = http.statusCode();
            if (done && code >= 200 && code < 300) ex.anySuccess = true;
            else if (fromEof) ex.lastError.format("eof(%zuB)", http.wireBytesReceived());
            else if (!done) ex.lastError = "http/gzip decode error";
            else ex.lastError.format("http %d", code);
            if (!fromEof && done && http.canKeepAlive() && ex.usedOnCurrentPage) {
                ex.keepAliveUrl = ex.currentUrl;
                ex.keepAliveStream = std::move(ex.stream);
            } else {
                streams.put(ex.stream);
            }
            ex.reusedKeepAlive = false;
            nextUrl(code);
            if (finalizePollIfDone(i, ex, urls)) --activeCount;
        };

        if (!ex.stream) {
            if (finalizePollIfDone(i, ex, urls)) {
                --activeCount;
                continue;
            }

            ex.currentUrl = &urls[ex.urlIndex];
            if (!ex.currentUrl->valid) {
                ex.lastError = "invalid url";
                ++ex.urlIndex;
                if (finalizePollIfDone(i, ex, urls)) --activeCount;
                continue;
            }
            ex.slot->http.reset();
            ex.slot->txPending.clear();
            appendHttpRequest(ex.slot->txPending, "GET", *ex.currentUrl, platform.preferScrapeGzip(), true);
            ex.reqSentMs = 0;
            ex.firstByteMs = 0;
            const uint64_t pollMs = static_cast<uint64_t>(std::max(refreshMs, ex.target.pollMs));
            const uint64_t timeoutMs =
                std::max((!ex.hasWarmedDelta || ex.currentUrl->isTls) ? kExporterFirstOrTlsTimeoutMs : kExporterTimeoutMs,
                         std::min(pollMs / 2, kExporterTimeoutMaxMs));
            if (ex.keepAliveStream && ex.keepAliveUrl == ex.currentUrl) {
                ex.stream = std::move(ex.keepAliveStream);
                ex.reusedKeepAlive = true;
                ex.connStartMs = 0;
                ex.connOpenMs = iterNowMs;
                ex.requestDeadlineMs = iterNowMs + timeoutMs;
            } else {
                if (ex.keepAliveStream) {
                    streams.put(ex.keepAliveStream);
                }
                ex.keepAliveUrl = nullptr;
                ex.reusedKeepAlive = false;
                ex.connStartMs = iterNowMs;
                ex.connOpenMs = 0;
                ex.stream = streams.take(platform);
                if (!ex.stream || !ex.stream->beginConnect(ex.currentUrl->host, ex.currentUrl->port,
                                                           ex.currentUrl->isTls, ex.target.tlsVerify)) {
                    ex.lastError = ex.stream ? ex.stream->lastError() : "no stream";
                    streams.put(ex.stream);
                    ++ex.urlIndex;
                    if (finalizePollIfDone(i, ex, urls)) --activeCount;
                    continue;
                }
                ex.requestDeadlineMs = iterNowMs + timeoutMs;
            }
        }

        if (ex.requestDeadlineMs > 0 && iterNowMs >= ex.requestDeadlineMs) {
            const char *stage = (ex.stream->state() != ITcpTlsStream::State::Open)
                                    ? "deadline(connect)"
                                    : (ex.slot->http.state() == HttpResponseParser::State::Headers
                                           ? "deadline(headers)"
                                           : "deadline(body)");
            const char *streamErr = ex.stream->lastError();
            ex.lastError.format("%s%s%s", stage, streamErr[0] ? "/" : "", streamErr);
            streams.put(ex.stream);
            ex.reusedKeepAlive = false;
            ++ex.urlIndex;
            if (finalizePollIfDone(i, ex, urls)) --activeCount;
            continue;
        }

        const auto st = ex.stream->pollConnect();
        if (st == ITcpTlsStream::State::Error || st == ITcpTlsStream::State::Idle) {
            ex.lastError = ex.stream->lastError()[0] ? ex.stream->lastError() : "connect failed";
            streams.put(ex.stream);
            if (ex.reusedKeepAlive) {
                ex.reusedKeepAlive = false;
                continue;
            }
            ++ex.urlIndex;
            if (finalizePollIfDone(i, ex, urls)) --activeCount;
            continue;
        }
        if (st != ITcpTlsStream::State::Open) {
            continue;
        }
        if (ex.connOpenMs == 0) ex.connOpenMs = platform.nowMs();

        if (!ex.slot->txPending.empty()) {
            const int nw = ex.stream->write(reinterpret_cast<const uint8_t *>(ex.slot->txPending.data()), ex.slot->txPending.size());
            if (nw < 0) {
                ex.lastError = "write failed";
                streams.put(ex.stream);
                if (ex.reusedKeepAlive) {
                    ex.reusedKeepAlive = false;
                    continue;
                }
                ++ex.urlIndex;
                if (finalizePollIfDone(i, ex, urls)) --activeCount;
                continue;
            }
            if (nw > 0) ex.slot->txPending.erase(0, static_cast<size_t>(nw));
        }
        if (ex.slot->txPending.empty() && ex.reqSentMs == 0) ex.reqSentMs = platform.nowMs();

        if (ex.slot->txPending.empty()) {
            char buf[4096];
            for (int iter = 0; iter < 16; ++iter) {
                const int nr = ex.stream->read(reinterpret_cast<uint8_t *>(buf), sizeof(buf));
                if (nr > 0) {
                    const uint64_t t0 = platform.nowMs();
                    if (ex.firstByteMs == 0) ex.firstByteMs = t0;
                    const auto hState = ex.slot->http.feed(buf, static_cast<size_t>(nr), [&](const char *chunk, size_t len) {
                        ex.curBytes += len;
                        ex.parser.feed(chunk, len);
                    });
                    ex.curParseMs += static_cast<uint32_t>(platform.nowMs() - t0);
                    if (hState == HttpResponseParser::State::Done || hState == HttpResponseParser::State::Error) {
                        finishResponse(false);
                        break;
                    }
                } else if (nr < 0) {
                    if (ex.reusedKeepAlive && ex.curBytes == 0 && ex.slot->http.state() == HttpResponseParser::State::Headers) {
                        // Server closed idle keep-alive socket; reconnect immediately on same URL!
                        streams.put(ex.stream);
                        ex.reusedKeepAlive = false;
                        break;
                    }
                    const uint64_t t0 = platform.nowMs();
                    ex.slot->http.finishEof([&](const char *chunk, size_t len) {
                        ex.curBytes += len;
                        ex.parser.feed(chunk, len);
                    });
                    ex.curParseMs += static_cast<uint32_t>(platform.nowMs() - t0);
                    finishResponse(true);
                    break;
                } else {
                    break;
                }
            }
        }

        // Half-open keep-alive detection. Evaluated only AFTER draining what's already buffered, so a
        // response that arrived while the main loop was busy rendering is never thrown away. The limit
        // scales with this host's normal TTFB so a slow-but-alive exporter isn't aborted + re-requested.
        if (ex.stream && ex.reusedKeepAlive && ex.reqSentMs > 0 && ex.slot->http.wireBytesReceived() == 0) {
            const uint64_t kaLimitMs = std::max<uint64_t>(1500, uint64_t{ex.lastTtfbMs} * 3);
            if (platform.nowMs() >= ex.reqSentMs + kaLimitMs) {
                ++ex.kaAbortCount;
                streams.put(ex.stream);
                ex.reusedKeepAlive = false;
            }
        }
    }
}

void ExporterPoller::commitFrame(uint64_t nowMs, int refreshMs, bool hasLocalSys, Snapshot &snapshot) {
    ++pageFrameSeq_;
    for (size_t i = 0; i < jobs_.size(); ++i) {
        ExporterJob &ex = *jobs_[i];
        if (!ex.usedOnCurrentPage) continue;

        const uint64_t pollMs = static_cast<uint64_t>(std::max(refreshMs, ex.target.pollMs));
        const uint64_t stepFrames = std::max<uint64_t>(1, (pollMs + refreshMs / 2) / refreshMs);
        // Synchronized page-wide step frame: all 2s cards on the page commit together on even frames!
        const bool isStepFrame = (pageFrameSeq_ <= 2) || ((pageFrameSeq_ % stepFrames) == 0);
        if (!isStepFrame) continue;

        if (ex.hasPendingResult) {
            snapshot.mergeFrom(ex.staged);
            ex.hasPendingResult = false;
            ++ex.pollCount;
        }
        // Every step frame, result or not: graphs move on at the poll rate and hold their last
        // column while a scrape is late ("_seq" moves only with a result).
        ++ex.stepTicks;
        snapshot.set(KeyBuf(ex.parser.prefix(), "_tick").view(), static_cast<double>(ex.stepTicks));
        if (!hasLocalSys && i == 0) snapshot.set("_tick", static_cast<double>(ex.stepTicks));
        if (!ex.active && !ex.scheduled) {
            // Safety net: (re)start the fetch pipeline if it went idle (e.g. after a page switch).
            ex.scheduled = true;
            ex.scheduledAtMs = nowMs + uint64_t{60} + static_cast<uint64_t>(ex.activeSlot * 30);
        }
    }
}

bool ExporterPoller::hasActiveWork(uint64_t nowMs) const {
    for (const auto &exPtr : jobs_) {
        if (exPtr->active) return true;
        if (exPtr->usedOnCurrentPage && exPtr->scheduled && nowMs >= exPtr->scheduledAtMs) {
            return true;
        }
    }
    return false;
}

}  // namespace yad
