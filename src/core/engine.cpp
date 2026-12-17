#include "yad/engine.hpp"
#include "yad/detail_format.hpp"
#include "yad/providers.hpp"

#if __has_include(<cjson/cJSON.h>)
#include <cjson/cJSON.h>
#else
#include <cJSON.h>
#endif

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#include <algorithm>
#include <cstdio>
#include <numeric>

namespace yad {

// gzip shrinks ~50-60 KB Prometheus scrapes to ~7 KB, but the ESP inflater buffers each
// compressed body and keeps a 32 KB window + 9 KB of tables. Without PSRAM (plain ESP32) that
// SRAM is worth more than the bandwidth: plain-text bodies stream through the parser unbuffered.
#if defined(ESP_PLATFORM) && !defined(CONFIG_SPIRAM)
static constexpr bool kScrapeGzip = false;
#else
static constexpr bool kScrapeGzip = true;
#endif

// Home Assistant connection setup: DNS + TCP + TLS + WebSocket upgrade + auth. Without it an
// unanswered SYN (e.g. a VPN route to a dead peer) keeps the stream "connecting" for the
// kernel's ~2 minutes, and a server that never answers the upgrade keeps it half-open forever.
static constexpr uint64_t kHaConnectTimeoutMs = 10000;
// A ping (every 30 s) with no reply at all within this long means the link is dead; without it a
// silently dropped connection only errors once TCP gives up retransmitting (~15 minutes).
static constexpr uint64_t kHaPongTimeoutMs = 10000;
// After this long disconnected, entity states are dropped so cards show "unknown" instead of
// stale values. Long enough that a quick reconnect doesn't flicker.
static constexpr uint64_t kHaStaleAfterMs = 30000;
// node_exporter: with no successful poll for this long, the exporter's values are removed so its
// cards show "--" instead of frozen numbers. Failed polls retry after 0.5 s, doubling up to 30 s.
static constexpr uint64_t kExporterStaleAfterMs = 15000;
static constexpr uint64_t kExporterRetryMinMs = 500;
static constexpr uint64_t kExporterRetryMaxMs = 30000;

static std::string trimLower(std::string_view sv);

YadEngine::YadEngine(IPlatform &platform, int width, int height, PixelFormat format, int stripHeight)
    : platform_(platform), view_(width, height, format, stripHeight) {
    localSys_ = platform_.createLocalSysProvider();
}

YadEngine::~YadEngine() {
    view_.setPipeWireProvider(nullptr);
    if (haStream_) haStream_->close();
    for (auto &ex : exporters_) {
        if (ex->stream) ex->stream->close();
        if (ex->keepAliveStream) ex->keepAliveStream->close();
    }
}

void YadEngine::resize(int width, int height) {
    view_.resize(width, height);
}

void YadEngine::setStripHeight(int stripHeight) {
    view_.setStripHeight(stripHeight);
}

void YadEngine::setPixelFormat(PixelFormat format) {
    view_.setPixelFormat(format);
}

void YadEngine::nextPage() {
    view_.nextPage();
    updateExporterUsageForCurrentPage(platform_.nowMs());
}

void YadEngine::prevPage() {
    view_.prevPage();
    updateExporterUsageForCurrentPage(platform_.nowMs());
}

void YadEngine::setPage(int idx) {
    view_.setPage(idx);
    updateExporterUsageForCurrentPage(platform_.nowMs());
}

bool YadEngine::hasPageSwitcher() const {
    return view_.hasPageSwitcher();
}

bool YadEngine::handleTap(int x, int y) {
    const int target = view_.hitTestPageSwitcher(x, y);
    if (target >= 0) {
        setPage(target);
        return true;
    }
    if (runTapAction(view_.hitTestPageSwitcherLink(x, y))) return true;
    std::string pwOutMatch, pwInMatch;
    if (view_.hitTestPipeWireErrors(x, y, pwOutMatch, pwInMatch)) {
        if (pipeWire_) pipeWire_->resetErrors(pwOutMatch, pwInMatch);
        return true;
    }
    if (runTapAction(view_.hitTestTapAction(x, y))) return true;
    if (config_.pages.empty()) return false;
    const int idx = std::clamp(view_.currentPage(), 0, static_cast<int>(config_.pages.size()) - 1);
    return runTapAction(std::string(config_.pages[idx].tapAction));
}

bool YadEngine::runTapAction(const std::string &action) {
    if (action.empty()) return false;
    if (action == "home") setPage(0);
    else if (action == "next") nextPage();
    else if (action == "prev") prevPage();
    else if (action.rfind("page:", 0) == 0) {
        // "page:<name>" (case-insensitive) or "page:<index>"
        const std::string target = trimLower(action.substr(5));
        for (size_t i = 0; i < config_.pages.size(); ++i) {
            if (trimLower(config_.pages[i].name) == target || std::to_string(i) == target) {
                setPage(static_cast<int>(i));
                return true;
            }
        }
        return false;
    } else if (action.rfind("app:", 0) == 0) {
        appRequest_ = trimLower(action.substr(4));
        return !appRequest_.empty();
    } else {
        return false;
    }
    return true;
}

std::string YadEngine::takeAppRequest() {
    std::string out;
    out.swap(appRequest_);
    return out;
}

void YadEngine::setSuspended(bool suspended) {
    if (suspended == suspended_) return;
    suspended_ = suspended;
    if (suspended) view_.release();
    else view_.restore();
    updateExporterUsageForCurrentPage(platform_.nowMs());
}

int YadEngine::getIntervalMs() const {
    if (!config_.pages.empty()) {
        const int idx = std::clamp(view_.currentPage(), 0, static_cast<int>(config_.pages.size()) - 1);
        if (config_.pages[idx].refreshMs > 0) {
            return std::max(100, config_.pages[idx].refreshMs);
        }
    }
    return std::max(100, config_.refreshMs);
}

uint64_t YadEngine::nextAlignedWallMs(uint64_t nowWallMs, uint64_t stepMs) {
    if (stepMs == 0) stepMs = 1000;
    const uint64_t align = std::gcd(stepMs, static_cast<uint64_t>(1000));
    if (align <= 1) return nowWallMs + stepMs;
    uint64_t next = ((nowWallMs / align) + 1) * align;
    if (stepMs > align && (next - nowWallMs) < 100) {
        next += align;
    }
    return next;
}

uint64_t YadEngine::advanceAlignedWallMs(uint64_t nextRenderWallMs, uint64_t nowWallMs, uint64_t stepMs) {
    if (stepMs == 0) stepMs = 1000;
    nextRenderWallMs += stepMs;
    if (nowWallMs >= nextRenderWallMs + stepMs) {
        return nextAlignedWallMs(nowWallMs, stepMs);
    }
    return nextRenderWallMs;
}

bool YadEngine::loadConfigFromJson(const char *jsonData, size_t jsonLen, std::string *error) {
    DashboardConfig cfg;
    if (!DashboardConfig::loadFromJson(jsonData, jsonLen, cfg, error)) return false;
    setConfig(std::move(cfg));
    return true;
}

bool YadEngine::loadConfigFromJson(const std::string &jsonText, std::string *error) {
    return loadConfigFromJson(jsonText.data(), jsonText.size(), error);
}

bool YadEngine::loadConfigFromFile(const std::string &path, std::string *error) {
    const std::string txt = platform_.readFileText(path);
    if (txt.empty()) {
        if (error) *error = "Failed to read config: " + path;
        return false;
    }
    return loadConfigFromJson(txt, error);
}

void YadEngine::setConfig(DashboardConfig config) {
    config_ = std::move(config);
    view_.setConfigRef(&config_);
    setupExporters();
    setupHa();
    setupPipeWire();
    hasLocalSample_ = false;
}

static std::string trimLower(std::string_view sv) {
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

static bool columnTargetsExporter(const ColumnConfig &col,
                                  const std::string &exporterName,
                                  bool isDefaultFallback,
                                  bool hasLocalSys) {
    const std::string ct = trimLower(col.cardType);
    if (ct != "btop_bar" && ct != "net_activity" && ct != "disk_activity" && ct != "ha_binary" &&
        ct != "sensor_dot") {
        return false;
    }
    const ParamMap &p = col.cardParams;
    if ((ct == "ha_binary" || ct == "sensor_dot") &&
        !p.contains("node_exporter") && !p.contains("source_host") && p.getString("source").empty()) {
        return false;
    }
    std::string host = p.contains("node_exporter") ? p.getString("node_exporter") : p.getString("source_host");
    host = trimLower(host);
    const std::string nameLower = trimLower(exporterName);
    if (!host.empty() && host != "local") {
        return host == nameLower;
    }
    return isDefaultFallback || (!hasLocalSys && nameLower == "default");
}

static std::string buildCollectSuffix(const DashboardConfig &cfg,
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
                if (!columnTargetsExporter(col, exporterName, isDefaultFallback, hasLocalSys)) continue;
                const std::string ct = trimLower(col.cardType);
                if (ct == "net_activity") {
                    needNet = true;
                    const std::string spec = trimLower(col.cardParams.getString("iface", "eth0"));
                    size_t pos = 0;
                    while (pos <= spec.size()) {
                        const size_t sep = spec.find_first_of("+,", pos);
                        if (trimLower(spec.substr(pos, sep == std::string::npos ? std::string::npos : sep - pos)) == "ip") {
                            needNetstat = true;
                        }
                        if (sep == std::string::npos) break;
                        pos = sep + 1;
                    }
                } else if (ct == "disk_activity") {
                    needDiskInfo = true;  // diskstats: byte counters + node_disk_info serial/rotational
                } else if (ct == "btop_bar") {
                    const std::string s = trimLower(col.cardParams.getString("source"));
                    const std::string d = trimLower(col.cardParams.getString("detail_source"));
                    if (s.rfind("cpu.", 0) == 0 || d.rfind("cpu.", 0) == 0) {
                        needCpu = true;
                        needHwmon = true;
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

// Keys (and key prefixes) the cards targeting this exporter read. Returns false when some card's
// needs are unknown, in which case nothing is filtered.
// The disk spec of a card that sums disks ("disk": "/+/mnt/data", "source": "disk.a+b.used_pct"),
// with the host prefix `pfx` removed; empty for any other card.
static std::string diskSumSpec(const ColumnConfig &col, const std::string &pfx) {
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
static std::vector<DiskSum> collectDiskSums(const DashboardConfig &cfg, const std::string &pfx, Pred forProvider) {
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

static bool buildExporterInterest(const DashboardConfig &cfg, const std::string &exporterName,
                                  bool isDefaultFallback, bool hasLocalSys, const std::string &pfx,
                                  KeyFilter &out) {
    out = KeyFilter{};
    std::string cp = pfx;  // key prefix of the column being scanned
    auto addExact = [&](const std::string &raw) {
        if (raw.empty()) return;
        const std::string k = cp + raw;
        if (std::find(out.exact.begin(), out.exact.end(), k) == out.exact.end()) out.exact.push_back(k);
    };
    auto addPrefix = [&](const std::string &raw) {
        const std::string k = cp + raw;
        if (std::find(out.prefixes.begin(), out.prefixes.end(), k) == out.prefixes.end()) out.prefixes.push_back(k);
    };
    auto stripHost = [&](std::string k) {
        if (!cp.empty() && k.compare(0, cp.size(), cp) == 0) k.erase(0, cp.size());
        return k;
    };
    addExact("_seq");
    for (const auto &page : cfg.pages) {
        for (const auto &row : page.rows) {
            for (const auto &col : row.columns) {
                if (!columnTargetsExporter(col, exporterName, isDefaultFallback, hasLocalSys)) continue;
                const std::string ct = trimLower(col.cardType);
                const ParamMap &p = col.cardParams;
                // Cards naming a host read "<host>.<key>"; host-less cards (default fallback) read "<key>".
                const std::string host = trimLower(p.contains("node_exporter") ? p.getString("node_exporter")
                                                                              : p.getString("source_host"));
                cp = (host.empty() || host == "local") ? std::string() : pfx;
                if (cp.empty()) addExact("_seq");
                DiskSum sum;
                if (parseDiskSum(diskSumSpec(col, cp), sum)) {
                    // A disk sum: the card reads only the sum's keys, which the parser computes.
                    addPrefix("disk." + sum.name + ".");
                } else if (ct == "btop_bar" || ct == "ha_binary" || ct == "sensor_dot") {
                    addExact(stripHost(p.getString("source")));
                    // A detail line ("mem.detail") is formatted by the card from numeric keys.
                    const std::string d = stripHost(p.getString("detail_source"));
                    std::vector<std::string> inputs;
                    if (detailInputs(d, &inputs)) {
                        for (const auto &k : inputs) addExact(k);
                    } else {
                        addExact(d);
                    }
                } else if (ct == "net_activity") {
                    const std::string spec = p.getString("iface", "eth0");
                    size_t pos = 0;
                    while (pos <= spec.size()) {
                        const size_t sep = spec.find_first_of("+,", pos);
                        const std::string item = trimLower(spec.substr(pos, sep == std::string::npos ? std::string::npos : sep - pos));
                        if (!item.empty()) addPrefix("net." + item + ".");
                        if (sep == std::string::npos) break;
                        pos = sep + 1;
                    }
                } else if (ct == "disk_activity") {
                    const std::string spec = p.getString("disk", "auto");
                    size_t pos = 0;
                    while (pos <= spec.size()) {
                        const size_t sep = spec.find_first_of("+,", pos);
                        std::string item = spec.substr(pos, sep == std::string::npos ? std::string::npos : sep - pos);
                        size_t a = 0, b = item.size();
                        while (a < b && (item[a] == ' ' || item[a] == '\t')) ++a;
                        while (b > a && (item[b - 1] == ' ' || item[b - 1] == '\t')) --b;
                        item = item.substr(a, b - a);
                        if (!item.empty()) addPrefix("disk." + item + ".");
                        if (sep == std::string::npos) break;
                        pos = sep + 1;
                    }
                } else {
                    return false;
                }
            }
        }
    }
    return true;
}

void YadEngine::setupExporters() {
    for (auto &ex : exporters_) {
        if (ex->stream) ex->stream->close();
        if (ex->keepAliveStream) ex->keepAliveStream->close();
    }
    exporters_.clear();

    if (localSys_) {
        localSys_->setDiskSums(collectDiskSums(config_, std::string(), [](const ColumnConfig &col) {
            const ParamMap &p = col.cardParams;
            const std::string host = trimLower(p.contains("node_exporter") ? p.getString("node_exporter")
                                                                          : p.getString("source_host"));
            return host.empty() || host == "local";
        }));
    }

    for (size_t i = 0; i < config_.nodeExporters.size(); ++i) {
        const auto &t = config_.nodeExporters[i];
        if (t.urls.empty()) continue;
        auto job = std::make_unique<ExporterJob>();
        job->target = t;
        const bool isDefaultFallback = (!localSys_ && i == 0);
        const std::string collectQs = buildCollectSuffix(config_, t.name, isDefaultFallback, localSys_ != nullptr);
        job->filteredUrls.reserve(t.urls.size());
        for (const auto &u : t.urls) {
            const ParsedUrl pu = ParsedUrl::parse(u, false);
            if (t.collectFilter && pu.valid && pu.path.find('?') == std::string::npos &&
                (pu.path == "/metrics" ||
                 (pu.path.size() >= 8 && pu.path.compare(pu.path.size() - 8, 8, "/metrics") == 0))) {
                job->filteredUrls.push_back(u + collectQs);
            } else {
                job->filteredUrls.push_back(u);
            }
        }
        job->useFiltered = t.collectFilter;
        const std::string pfx = (t.name.empty() || t.name == "default") ? std::string() : (t.name + ".");
        job->parser.setPrefix(pfx);
        if (!pfx.empty() &&
            buildExporterInterest(config_, t.name, isDefaultFallback, localSys_ != nullptr, pfx, job->interest)) {
            job->staged.setFilter(&job->interest);
        }
        job->parser.setFallbackCpuFreqHz(t.cpuFreqGhz * 1e9);
        job->parser.setLoadBaseline(t.loadBaseline);
        job->diskSums = collectDiskSums(config_, pfx, [&](const ColumnConfig &col) {
            return columnTargetsExporter(col, t.name, isDefaultFallback, localSys_ != nullptr);
        });
        job->parser.setDiskSums(job->diskSums);
        exporters_.push_back(std::move(job));
    }
    updateExporterUsageForCurrentPage(platform_.nowMs());
}

void YadEngine::updateExporterUsageForCurrentPage(uint64_t nowMs) {
    if (config_.pages.empty()) return;
    const int idx = std::clamp(view_.currentPage(), 0, static_cast<int>(config_.pages.size()) - 1);
    const PageConfig &page = config_.pages[idx];

    pageFrameSeq_ = 0;
    int slot = 0;
    for (size_t i = 0; i < exporters_.size(); ++i) {
        ExporterJob &ex = *exporters_[i];
        const bool isDefaultFallback = (!localSys_ && i == 0);
        bool used = false;
        // Suspended: no page is on screen, so no exporter is in use.
        for (const auto &row : suspended_ ? Span<RowConfig>() : page.rows) {
            for (const auto &col : row.columns) {
                if (columnTargetsExporter(col, ex.target.name, isDefaultFallback, localSys_ != nullptr)) {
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
                // Release everything this host's parsing holds (disk/net/hwmon maps, buffers): on a
                // board without PSRAM, six visited hosts would otherwise keep ~10 KB each. Coming
                // back re-runs the baseline + quick delta poll, so rates are live again within ~0.5 s.
                const std::string pfx = ex.parser.prefix();
                ex.parser = NodeExporterParser();
                ex.parser.setPrefix(pfx);
                ex.parser.setFallbackCpuFreqHz(ex.target.cpuFreqGhz * 1e9);
                ex.parser.setLoadBaseline(ex.target.loadBaseline);
                ex.parser.setDiskSums(ex.diskSums);
                ex.hasWarmedDelta = false;
                ex.staged = Snapshot();
                if (!ex.interest.exact.empty() || !ex.interest.prefixes.empty()) ex.staged.setFilter(&ex.interest);
                ex.http.releaseBuffers();
                std::string().swap(ex.txPending);
            }
            if (ex.active) {
                if (ex.stream) {
                    ex.stream->close();
                    ex.stream.reset();
                }
                ex.active = false;
                ex.reusedKeepAlive = false;
            }
            if (ex.keepAliveStream) {
                ex.keepAliveStream->close();
                ex.keepAliveStream.reset();
                ex.keepAliveUrl.clear();
            }
        }
        ex.usedOnCurrentPage = used;
    }
}

std::vector<YadEngine::ExporterDiag> YadEngine::exporterDiagnostics() const {
    std::vector<ExporterDiag> out;
    out.reserve(exporters_.size());
    for (const auto &exPtr : exporters_) {
        const ExporterJob &ex = *exPtr;
        ExporterDiag d;
        d.name = ex.target.name;
        d.activeOnPage = ex.usedOnCurrentPage;
        d.lastDurationMs = ex.lastDurationMs;
        d.maxDurationMs = ex.maxDurationMs;
        d.lastParseMs = ex.lastParseMs;
        d.lastBytes = ex.lastBytes;
        d.pollCount = ex.pollCount;
        d.failCount = ex.failCount;
        d.lastCompleteMs = ex.lastCompleteMs;
        d.lastError = ex.lastError;
        d.lastConnectMs = ex.lastConnectMs;
        d.lastTtfbMs = ex.lastTtfbMs;
        d.lastBodyMs = ex.lastBodyMs;
        d.serverMs = ex.lastServerMs;
        d.slowCollector = ex.lastSlowCollector;
        d.reusedKeepAlive = ex.lastReused;
        d.filtered = ex.useFiltered;
        d.kaAbortCount = ex.kaAbortCount;
        d.slowPollCount = ex.slowPollCount;
        d.lastSlowPoll = ex.lastSlowPoll;
        out.push_back(std::move(d));
    }
    return out;
}

std::string YadEngine::resolveHaToken(const HomeAssistantConfig &ha) const {
    auto trimCopy = [](std::string s) {
        size_t a = 0;
        while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
        size_t b = s.size();
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
        return s.substr(a, b - a);
    };

    if (!ha.token.empty()) return trimCopy(ha.token);
    if (!ha.tokenEnv.empty()) {
        const std::string env = trimCopy(platform_.resolveEnv(ha.tokenEnv));
        if (!env.empty()) return env;
    }
    if (!ha.tokenFile.empty()) {
        std::string path = ha.tokenFile;
        if (path.size() >= 2 && path[0] == '~' && path[1] == '/') {
            const std::string home = platform_.resolveEnv("HOME");
            if (!home.empty()) path = home + path.substr(1);
        }
        const std::string raw = trimCopy(platform_.readFileText(path));
        if (!raw.empty()) {
            if (path.size() > 5 && path.substr(path.size() - 5) == ".json") {
                if (cJSON *doc = cJSON_Parse(raw.c_str())) {
                    const cJSON *tk = cJSON_GetObjectItemCaseSensitive(doc, "token");
                    std::string res;
                    if (cJSON_IsString(tk) && tk->valuestring) res = trimCopy(tk->valuestring);
                    cJSON_Delete(doc);
                    if (!res.empty()) return res;
                }
            }
            return raw;
        }
    }
    return {};
}

void YadEngine::setupHa() {
    if (haStream_) {
        haStream_->close();
        haStream_.reset();
    }
    haWs_.reset();
    haTxPending_.clear();
    haEnabled_ = false;
    haStatus_.clear();

    const std::string token = resolveHaToken(config_.homeAssistant);
    haProto_.configure(token, extractWatchedEntities(config_));

    if (config_.homeAssistant.url.empty()) {
        haStatus_ = "no URL";
        return;
    }
    if (token.empty()) {
        haStatus_ = "no token";
        return;
    }

    haUrl_ = ParsedUrl::parse(config_.homeAssistant.url, true);
    if (!haUrl_.valid) {
        haStatus_ = "invalid URL";
        return;
    }
    if (haUrl_.path.empty() || haUrl_.path == "/") {
        haUrl_.path = "/api/websocket";
    }

    haEnabled_ = true;
    haInitialDelay_ = !exporters_.empty();
    haReconnectDelayMs_ = 2000;
    haNextReconnectMs_ = 0;
    haPingSentMs_ = 0;
    haDownSinceMs_ = 0;
    haStatesCleared_ = false;
    haStatus_ = "connecting...";
}

void YadEngine::setupPipeWire() {
    bool needPipeWire = false;
    for (const auto &page : config_.pages) {
        for (const auto &row : page.rows) {
            for (const auto &col : row.columns) {
                if (trimLower(col.cardType) == "pipewire_errors") {
                    needPipeWire = true;
                    break;
                }
            }
            if (needPipeWire) break;
        }
        if (needPipeWire) break;
    }

    if (needPipeWire) {
        if (!pipeWire_) {
            pipeWire_ = platform_.createPipeWireProvider();
        }
        view_.setPipeWireProvider(pipeWire_.get());
    } else if (pipeWire_) {
        view_.setPipeWireProvider(nullptr);
        pipeWire_.reset();
    }
}

void YadEngine::stepExporters(uint64_t nowMs) {
    auto finalizePollIfDone = [&](size_t idx, ExporterJob &ex, const std::vector<std::string> &urls) -> bool {
        if (ex.stream || ex.urlIndex < urls.size()) return false;
        const uint64_t doneMs = platform_.nowMs();
        ex.active = false;
        const uint32_t durMs = (doneMs >= ex.lastStartMs)
                                   ? static_cast<uint32_t>(doneMs - ex.lastStartMs)
                                   : 0u;
        ex.lastDurationMs = durMs;
        ex.lastParseMs = ex.curParseMs;
        ex.lastBytes = ex.http.wireBytesReceived() > 0 ? ex.http.wireBytesReceived() : ex.curBytes;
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
                const bool defaultFallback = (!localSys_ && idx == 0);
                ex.staged.clear();
                ex.parser.endPoll(doneMs / 1000.0, ex.staged, defaultFallback);  // filtered like every poll
                for (const auto &kv : ex.staged.entries()) snapshot_.setIfChanged(kv.first, kv.second);
                ex.staged.clear();
                ex.hasWarmedDelta = true;
                ++ex.pollCount;
                ex.scheduled = true;
                ex.scheduledAtMs = doneMs + uint64_t{350};
            } else {
                // Pipelined: parse into a private staged snapshot (rates use the real completion
                // timestamp), then immediately queue the next fetch. beginFrame() publishes the newest
                // staged result on every 2 s step frame, so network latency never has to fit the frame window.
                const bool defaultFallback = (!localSys_ && idx == 0);
                ex.staged.clear();
                ex.parser.endPoll(doneMs / 1000.0, ex.staged, defaultFallback);
                ex.hasPendingResult = true;
                ex.pendingResultMs = doneMs;
                if (ex.usedOnCurrentPage) {
                    const int refreshMs = getIntervalMs();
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
            if (!ex.staleCleared && ex.lastSuccessMs != 0 && doneMs - ex.lastSuccessMs >= kExporterStaleAfterMs) {
                for (const auto &kv : ex.staged.entries()) snapshot_.erase(kv.first);
                if (!ex.parser.prefix().empty()) snapshot_.erasePrefix(ex.parser.prefix());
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
        return true;
    };

    int activeCount = 0;
    for (const auto &e : exporters_) {
        if (e->active) ++activeCount;
    }
    // Weak 2.4 GHz links (-75 dBm) collapse with 4 simultaneous response bursts; 2 in flight is clean.
    constexpr int kMaxConcurrentScrapes = 2;

    for (size_t i = 0; i < exporters_.size(); ++i) {
        const uint64_t iterNowMs = platform_.nowMs();
        ExporterJob &ex = *exporters_[i];
        if (!ex.active) {
            if (!ex.usedOnCurrentPage || !ex.scheduled) continue;
            if (iterNowMs < ex.scheduledAtMs || activeCount >= kMaxConcurrentScrapes) continue;
            ex.scheduled = false;
            ex.active = true;
            ++activeCount;
            ex.anySuccess = false;
            ex.urlIndex = 0;
            ex.curBytes = 0;
            ex.curParseMs = 0;
            ex.lastStartMs = iterNowMs;
            ex.parser.beginPoll();
            ex.stream.reset();
        }

        const auto &urls = ex.useFiltered ? ex.filteredUrls : ex.target.urls;

        if (!ex.stream) {
            if (finalizePollIfDone(i, ex, urls)) {
                --activeCount;
                continue;
            }

            const std::string &targetUrl = urls[ex.urlIndex];
            ex.currentUrl = ParsedUrl::parse(targetUrl, false);
            if (!ex.currentUrl.valid) {
                ex.lastError = "invalid url";
                ++ex.urlIndex;
                if (finalizePollIfDone(i, ex, urls)) --activeCount;
                continue;
            }
            ex.http.reset();
            ex.txPending = buildHttpGetRequest(ex.currentUrl, kScrapeGzip, true);
            ex.reqSentMs = 0;
            ex.firstByteMs = 0;
            const uint64_t timeoutMs = !ex.hasWarmedDelta ? 5500ULL : (ex.currentUrl.isTls ? 5500ULL : 4500ULL);
            if (ex.keepAliveStream && ex.keepAliveUrl == targetUrl) {
                ex.stream = std::move(ex.keepAliveStream);
                ex.reusedKeepAlive = true;
                ex.connStartMs = 0;
                ex.connOpenMs = iterNowMs;
                ex.requestDeadlineMs = iterNowMs + timeoutMs;
            } else {
                if (ex.keepAliveStream) {
                    ex.keepAliveStream->close();
                    ex.keepAliveStream.reset();
                }
                ex.keepAliveUrl.clear();
                ex.reusedKeepAlive = false;
                ex.connStartMs = iterNowMs;
                ex.connOpenMs = 0;
                ex.stream = platform_.createStream();
                if (!ex.stream || !ex.stream->beginConnect(ex.currentUrl.host, ex.currentUrl.port,
                                                           ex.currentUrl.isTls, ex.target.tlsVerify)) {
                    ex.lastError = ex.stream ? ex.stream->lastError() : "stream alloc";
                    ex.stream.reset();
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
                                    : (ex.http.state() == HttpResponseParser::State::Headers
                                           ? "deadline(headers)"
                                           : "deadline(body)");
            ex.lastError = stage + (ex.stream->lastError().empty() ? std::string() : ("/" + ex.stream->lastError()));
            ex.stream->close();
            ex.stream.reset();
            ex.reusedKeepAlive = false;
            ++ex.urlIndex;
            if (finalizePollIfDone(i, ex, urls)) --activeCount;
            continue;
        }

        const auto st = ex.stream->pollConnect();
        if (st == ITcpTlsStream::State::Error || st == ITcpTlsStream::State::Idle) {
            ex.lastError = ex.stream->lastError().empty() ? "connect failed" : ex.stream->lastError();
            ex.stream->close();
            ex.stream.reset();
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
        if (ex.connOpenMs == 0) ex.connOpenMs = platform_.nowMs();

        if (!ex.txPending.empty()) {
            const int nw = ex.stream->write(reinterpret_cast<const uint8_t *>(ex.txPending.data()), ex.txPending.size());
            if (nw < 0) {
                ex.lastError = "write failed";
                ex.stream->close();
                ex.stream.reset();
                if (ex.reusedKeepAlive) {
                    ex.reusedKeepAlive = false;
                    continue;
                }
                ++ex.urlIndex;
                if (finalizePollIfDone(i, ex, urls)) --activeCount;
                continue;
            }
            if (nw > 0) ex.txPending.erase(0, static_cast<size_t>(nw));
        }
        if (ex.txPending.empty() && ex.reqSentMs == 0) ex.reqSentMs = platform_.nowMs();

        if (ex.txPending.empty()) {
            char buf[4096];
            for (int iter = 0; iter < 16; ++iter) {
                const int nr = ex.stream->read(reinterpret_cast<uint8_t *>(buf), sizeof(buf));
                if (nr > 0) {
                    const uint64_t t0 = platform_.nowMs();
                    if (ex.firstByteMs == 0) ex.firstByteMs = t0;
                    const auto hState = ex.http.feed(buf, static_cast<size_t>(nr), [&](const char *chunk, size_t len) {
                        ex.curBytes += len;
                        ex.parser.feed(chunk, len);
                    });
                    ex.curParseMs += static_cast<uint32_t>(platform_.nowMs() - t0);
                    if (hState == HttpResponseParser::State::Done || hState == HttpResponseParser::State::Error) {
                        const int code = ex.http.statusCode();
                        if (hState == HttpResponseParser::State::Done && code >= 200 && code < 300) {
                            ex.anySuccess = true;
                        } else {
                            ex.lastError = (hState == HttpResponseParser::State::Error)
                                               ? "http/gzip decode error"
                                               : ("http " + std::to_string(code));
                        }
                        if (hState == HttpResponseParser::State::Done && ex.http.canKeepAlive() && ex.usedOnCurrentPage) {
                            ex.keepAliveUrl = urls[ex.urlIndex];
                            ex.keepAliveStream = std::move(ex.stream);
                        } else {
                            ex.stream->close();
                            ex.stream.reset();
                        }
                        ex.reusedKeepAlive = false;
                        if (ex.useFiltered && code == 400) {
                            ex.useFiltered = false;
                            ex.parser.beginPoll();
                        } else {
                            ++ex.urlIndex;
                        }
                        if (finalizePollIfDone(i, ex, urls)) --activeCount;
                        break;
                    }
                } else if (nr < 0) {
                    if (ex.reusedKeepAlive && ex.curBytes == 0 && ex.http.state() == HttpResponseParser::State::Headers) {
                        // Server closed idle keep-alive socket; reconnect immediately on same URL!
                        ex.stream->close();
                        ex.stream.reset();
                        ex.reusedKeepAlive = false;
                        break;
                    }
                    const uint64_t t0 = platform_.nowMs();
                    ex.http.finishEof([&](const char *chunk, size_t len) {
                        ex.curBytes += len;
                        ex.parser.feed(chunk, len);
                    });
                    ex.curParseMs += static_cast<uint32_t>(platform_.nowMs() - t0);
                    const int code = ex.http.statusCode();
                    if (ex.http.state() == HttpResponseParser::State::Done && code >= 200 && code < 300) {
                        ex.anySuccess = true;
                    } else {
                        ex.lastError = "eof(" + std::to_string(ex.http.wireBytesReceived()) + "B)";
                    }
                    ex.stream->close();
                    ex.stream.reset();
                    ex.reusedKeepAlive = false;
                    if (ex.useFiltered && code == 400) {
                        ex.useFiltered = false;
                        ex.parser.beginPoll();
                    } else {
                        ++ex.urlIndex;
                    }
                    if (finalizePollIfDone(i, ex, urls)) --activeCount;
                    break;
                } else {
                    break;
                }
            }
        }

        // Half-open keep-alive detection. Evaluated only AFTER draining what's already buffered, so a
        // response that arrived while the main loop was busy rendering is never thrown away. The limit
        // scales with this host's normal TTFB so a slow-but-alive exporter isn't aborted + re-requested.
        if (ex.stream && ex.reusedKeepAlive && ex.reqSentMs > 0 && ex.http.wireBytesReceived() == 0) {
            const uint64_t kaLimitMs = std::max<uint64_t>(1500, uint64_t{ex.lastTtfbMs} * 3);
            if (platform_.nowMs() >= ex.reqSentMs + kaLimitMs) {
                ++ex.kaAbortCount;
                ex.stream->close();
                ex.stream.reset();
                ex.reusedKeepAlive = false;
            }
        }
    }
}

void YadEngine::stepHa(uint64_t nowMs) {
    if (!haEnabled_ || haProto_.authFailed()) return;

    if (haDownSinceMs_ != 0 && !haStatesCleared_ && nowMs - haDownSinceMs_ >= kHaStaleAfterMs) {
        haProto_.clearStates();
        snapshot_.erasePrefix("ha.");
        haStatesCleared_ = true;
    }

    if (haInitialDelay_) {
        haInitialDelay_ = false;
        // Let initial cold DNS/ARP + exporter warmup finish before starting TLS 1.3 handshake!
        haNextReconnectMs_ = nowMs + 3000ULL;
        return;
    }

    auto scheduleReconnect = [&](const std::string &err) {
        if (haStream_) {
            haStream_->close();
            haStream_.reset();
        }
        haProto_.onDisconnected();
        haWs_.reset();
        haTxPending_.clear();
        haStatus_ = err.empty() ? "disconnected" : err;
        haPingSentMs_ = 0;
        if (haDownSinceMs_ == 0) haDownSinceMs_ = nowMs;
        haNextReconnectMs_ = nowMs + haReconnectDelayMs_;
        haReconnectDelayMs_ = std::min<uint32_t>(30000, haReconnectDelayMs_ * 2);
    };

    if (!haStream_) {
        if (nowMs < haNextReconnectMs_) return;
        haStream_ = platform_.createStream();
        if (!haStream_ || !haStream_->beginConnect(haUrl_.host, haUrl_.port,
                                                   haUrl_.isTls, config_.homeAssistant.tlsVerify)) {
            scheduleReconnect(haStream_ ? haStream_->lastError() : "stream init failed");
            return;
        }
        haWs_.reset();
        uint8_t rnd[16];
        platform_.fillRandom(rnd, sizeof(rnd));
        haTxPending_ = haWs_.buildUpgradeRequest(haUrl_, rnd);
        haProto_.onConnected();
        haConnectDeadlineMs_ = nowMs + kHaConnectTimeoutMs;
    }

    const auto st = haStream_->pollConnect();
    if (st == ITcpTlsStream::State::Error || st == ITcpTlsStream::State::Idle) {
        scheduleReconnect(haStream_->lastError());
        return;
    }
    if (st != ITcpTlsStream::State::Open) {
        if (nowMs >= haConnectDeadlineMs_) scheduleReconnect("connect timeout");
        return;
    }
    // The deadline also covers the WebSocket upgrade and auth: a server that accepts the
    // connection but never answers would otherwise keep it half-open forever.
    if (!haProto_.isConnected() && haConnectDeadlineMs_ != 0 && nowMs >= haConnectDeadlineMs_) {
        scheduleReconnect("handshake timeout");
        return;
    }

    if (haPingSentMs_ != 0 && nowMs - haPingSentMs_ >= kHaPongTimeoutMs) {
        scheduleReconnect("ping timeout");
        return;
    }
    if (haProto_.isConnected() && nowMs >= haNextPingMs_) {
        uint8_t mask[4];
        platform_.fillRandom(mask, sizeof(mask));
        haTxPending_ += haWs_.encodePingFrame(mask);
        haNextPingMs_ = nowMs + 30000;
        if (haPingSentMs_ == 0) haPingSentMs_ = nowMs;
    }

    if (!haTxPending_.empty()) {
        const int nw = haStream_->write(reinterpret_cast<const uint8_t *>(haTxPending_.data()), haTxPending_.size());
        if (nw < 0) {
            scheduleReconnect(haStream_->lastError());
            return;
        }
        if (nw > 0) haTxPending_.erase(0, static_cast<size_t>(nw));
    }

    char buf[4096];
    for (int iter = 0; iter < 8; ++iter) {
        const int nr = haStream_->read(reinterpret_cast<uint8_t *>(buf), sizeof(buf));
        if (nr > 0) {
            haPingSentMs_ = 0;  // anything from the server (pong or event) proves the link is alive
            haWs_.feed(
                buf,
                static_cast<size_t>(nr),
                [&](const std::string &textMsg) {
                    std::vector<std::string> outMsgs;
                    haProto_.onTextMessage(textMsg, outMsgs);
                    if (haProto_.isConnected()) {
                        haStatus_ = "connected";
                        haReconnectDelayMs_ = 2000;
                        haDownSinceMs_ = 0;
                        haStatesCleared_ = false;
                        haConnectDeadlineMs_ = 0;
                        if (haNextPingMs_ == 0) haNextPingMs_ = nowMs + 30000;
                    } else if (haProto_.authFailed()) {
                        haStatus_ = haProto_.lastError();
                    }
                    for (const auto &m : outMsgs) {
                        uint8_t mask[4];
                        platform_.fillRandom(mask, sizeof(mask));
                        haTxPending_ += haWs_.encodeTextFrame(m, mask);
                    }
                },
                haTxPending_);

            if (haWs_.state() == WebSocketFramer::State::Closed || haWs_.state() == WebSocketFramer::State::Error) {
                scheduleReconnect("ws closed");
                return;
            }
            if (haProto_.authFailed()) {
                haStream_->close();
                haStream_.reset();
                return;
            }
        } else if (nr < 0) {
            scheduleReconnect(haStream_->lastError());
            return;
        } else {
            break;
        }
    }

    if (!haTxPending_.empty()) {
        const int nw = haStream_->write(reinterpret_cast<const uint8_t *>(haTxPending_.data()), haTxPending_.size());
        if (nw > 0) haTxPending_.erase(0, static_cast<size_t>(nw));
    }
}

bool YadEngine::hasActiveWork() const {
    const uint64_t now = platform_.nowMs();
    for (const auto &exPtr : exporters_) {
        if (exPtr->active) return true;
        if (exPtr->usedOnCurrentPage && exPtr->scheduled && now >= exPtr->scheduledAtMs) {
            return true;
        }
    }
    return false;
}

void YadEngine::step(uint64_t nowMs) {
    stepHa(nowMs);
    stepExporters(nowMs);
}

void YadEngine::beginFrame(uint64_t nowMs, std::time_t nowWallSec, bool sampleSensors) {
    if (suspended_) return;
    if (sampleSensors || !hasLocalSample_) {
        if (localSys_) {
            localSys_->sample(snapshot_);
            ++localSeq_;
            snapshot_.set("_seq", static_cast<double>(localSeq_));
            hasLocalSample_ = true;
        }
    }

    if (sampleSensors) {
        ++pageFrameSeq_;
        const int refreshMs = getIntervalMs();
        for (size_t i = 0; i < exporters_.size(); ++i) {
            ExporterJob &ex = *exporters_[i];
            if (!ex.usedOnCurrentPage) continue;

            const uint64_t pollMs = static_cast<uint64_t>(std::max(refreshMs, ex.target.pollMs));
            const uint64_t stepFrames = std::max<uint64_t>(1, (pollMs + refreshMs / 2) / refreshMs);
            // Synchronized page-wide step frame: all 2s cards on the page commit together on even frames!
            const bool isStepFrame = (pageFrameSeq_ <= 2) || ((pageFrameSeq_ % stepFrames) == 0);
            if (!isStepFrame) continue;

            if (ex.hasPendingResult) {
                for (const auto &kv : ex.staged.entries()) {
                    snapshot_.setIfChanged(kv.first, kv.second);
                }
                ex.hasPendingResult = false;
                ++ex.pollCount;
            }
            if (!ex.active && !ex.scheduled) {
                // Safety net: (re)start the fetch pipeline if it went idle (e.g. after a page switch).
                ex.scheduled = true;
                ex.scheduledAtMs = nowMs + uint64_t{60} + static_cast<uint64_t>(ex.activeSlot * 30);
            }
        }
    }

    haProto_.mergeIntoSnapshot(snapshot_);
    const std::time_t wallSec = (nowWallSec != 0) ? nowWallSec : platform_.nowWallSec();
    view_.prepareFrame(snapshot_, nowMs, wallSec);
}

const Framebuffer &YadEngine::renderStrip(int y, int lineCount) {
    if (suspended_) return view_.framebuffer();
    view_.renderStrip(snapshot_, y, lineCount);
    return view_.framebuffer();
}

const Framebuffer &YadEngine::getFrame(uint64_t nowMs, std::time_t nowWallSec, bool sampleSensors) {
    beginFrame(nowMs, nowWallSec, sampleSensors);
    return renderStrip(0, view_.stripHeight());
}

}  // namespace yad
