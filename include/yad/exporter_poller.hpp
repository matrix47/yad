#pragma once

#include "yad/config.hpp"
#include "yad/net_proto.hpp"
#include "yad/platform.hpp"
#include "yad/providers.hpp"
#include "yad/stream_pool.hpp"
#include "yad/text_buf.hpp"
#include "yad/types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace yad {

// The "?collect[]=..." query for one exporter: the node_exporter collectors its cards need.
std::string buildCollectSuffix(const DashboardConfig &cfg,
                               const std::string &exporterName,
                               bool isDefaultFallback,
                               bool hasLocalSys);

// One exporter's numbers; the texts stay valid until the next step().
struct ExporterDiag {
    const char *name = "";
    bool activeOnPage = false;
    uint32_t lastDurationMs = 0;
    uint32_t maxDurationMs = 0;
    uint32_t lastParseMs = 0;
    size_t lastBytes = 0;
    uint64_t pollCount = 0;
    uint64_t failCount = 0;
    uint64_t lastCompleteMs = 0;
    const char *lastError = "";  // "" for none
    // Phase breakdown of the last poll (answers "is it the host, the network or us?"):
    uint32_t lastConnectMs = 0;   // TCP/TLS connect; 0 when a keep-alive socket was reused
    uint32_t lastTtfbMs = 0;      // request written -> first response byte (host + RTT + our read latency)
    uint32_t lastBodyMs = 0;      // first byte -> response complete
    int32_t serverMs = -1;        // slowest host collector (node_scrape_collector_duration_seconds)
    const char *slowCollector = "";
    bool reusedKeepAlive = false;
    bool filtered = true;         // false => collect[] got HTTP 400, fell back to the full /metrics
    uint64_t kaAbortCount = 0;    // stalled keep-alive sockets abandoned + re-requested
    uint64_t slowPollCount = 0;   // polls slower than kSlowPollMs
    const char *lastSlowPoll = "";  // phase breakdown of the most recent slow poll
};

// node_exporter HTTP scheduler, keep-alive and retry state machine (direct value member of YadEngine).
class ExporterPoller {
public:
    ~ExporterPoller();

    void close();
    void configure(IPlatform &platform,
                   StreamPool &streams,
                   const DashboardConfig &cfg,
                   const std::shared_ptr<const KeyTable> &keys,
                   ILocalSysProvider *localSys,
                   int currentPage,
                   bool suspended);
    void updatePageUsage(StreamPool &streams,
                         const DashboardConfig &cfg,
                         int currentPage,
                         bool suspended,
                         bool hasLocalSys,
                         uint64_t nowMs);
    void step(IPlatform &platform,
              StreamPool &streams,
              int refreshMs,
              bool hasLocalSys,
              Snapshot &snapshot);
    void commitFrame(uint64_t nowMs, int refreshMs, bool hasLocalSys, Snapshot &snapshot);
    bool hasActiveWork(uint64_t nowMs) const;

    size_t count() const { return jobs_.size(); }
    ExporterDiag diagnostics(size_t index) const;

private:
    // What a scrape in flight needs: the tables it fills, the response parser and the request.
    // kMaxConcurrentScrapes of them, shared by the hosts, made when the config is set.
    static constexpr int kMaxConcurrentScrapes = 2;
    struct ScrapeSlot {
        NodeExporterScratch tables;
        HttpResponseParser http;
        std::string txPending;
        bool inUse = false;
    };

    struct ExporterJob {
        NodeExporterTarget target;
        std::vector<ParsedUrl> parsedUrls;          // target.urls, parsed when the config is set
        std::vector<ParsedUrl> parsedFilteredUrls;  // the same with collect[] (where it applies)
        NodeExporterParser parser;
        Snapshot staged;  // keys under its prefix (see configure)
        std::vector<DiskSum> diskSums;  // disk sums its cards show; the parser computes them
        std::unique_ptr<ITcpTlsStream> stream;
        std::unique_ptr<ITcpTlsStream> keepAliveStream;
        const ParsedUrl *keepAliveUrl = nullptr;  // the URL keepAliveStream is connected to
        ScrapeSlot *slot = nullptr;               // while active
        const ParsedUrl *currentUrl = nullptr;
        size_t urlIndex = 0;
        uint64_t scheduledAtMs = 0;
        uint64_t lastStartMs = 0;
        uint64_t lastCompleteMs = 0;
        uint64_t pendingResultMs = 0;
        uint64_t requestDeadlineMs = 0;
        uint64_t connStartMs = 0;  // 0 => keep-alive reuse
        uint64_t connOpenMs = 0;
        uint64_t reqSentMs = 0;
        uint64_t firstByteMs = 0;
        uint32_t lastConnectMs = 0;
        uint32_t lastTtfbMs = 0;
        uint32_t lastBodyMs = 0;
        int32_t lastServerMs = -1;
        TextBuf<48> lastSlowCollector;
        uint64_t kaAbortCount = 0;
        uint64_t slowPollCount = 0;
        TextBuf<160> lastSlowPoll;
        bool lastReused = false;
        uint64_t pollCount = 0;
        uint32_t stepTicks = 0;        // its step frames on this page, published as "_tick"
        uint64_t failCount = 0;
        uint32_t failStreak = 0;       // failed polls in a row; drives the retry backoff
        uint64_t lastSuccessMs = 0;    // 0 = no successful poll yet
        bool staleCleared = false;     // this outage's stale values were already removed
        uint32_t curParseMs = 0;
        uint32_t lastParseMs = 0;
        uint32_t lastDurationMs = 0;
        uint32_t maxDurationMs = 0;
        size_t curBytes = 0;
        size_t lastBytes = 0;
        TextBuf<96> lastError;
        int activeSlot = 0;
        int framesUntilUpdate = 0;
        bool scheduled = false;
        bool hasPendingResult = false;
        bool active = false;
        bool reusedKeepAlive = false;
        bool anySuccess = false;
        bool useFiltered = true;
        bool usedOnCurrentPage = false;
        bool hasWarmedDelta = false;
    };

    ScrapeSlot *takeSlot();
    static void endScrape(ExporterJob &ex);  // gives its slot back

    std::vector<std::unique_ptr<ExporterJob>> jobs_;
    std::unique_ptr<ScrapeSlot> slots_[kMaxConcurrentScrapes];  // none without exporters
    uint64_t pageFrameSeq_ = 0;
};

}  // namespace yad
