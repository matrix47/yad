#pragma once

#include "yad/config.hpp"
#include "yad/net_proto.hpp"
#include "yad/platform.hpp"
#include "yad/providers.hpp"
#include "yad/view.hpp"
#include <memory>
#include <string>
#include <vector>

namespace yad {

class YadEngine {
public:
    // stripHeight == 0 allocates the full width*height framebuffer (default).
    // stripHeight > 0 allocates only width*min(height, stripHeight) rows in RAM for
    // per-line (stripHeight=1) or per-strip rendering via beginFrame() + renderStrip()/renderLine*().
    YadEngine(IPlatform &platform,
              int width = 320,
              int height = 240,
              PixelFormat format = PixelFormat::RGB32,
              int stripHeight = 0);
    ~YadEngine();

    bool loadConfigFromJson(const char *jsonData, size_t jsonLen, std::string *error = nullptr);
    bool loadConfigFromJson(const std::string &jsonText, std::string *error = nullptr);
    bool loadConfigFromFile(const std::string &path, std::string *error = nullptr);
    void setConfig(DashboardConfig config);
    const DashboardConfig &config() const { return config_; }

    void resize(int width, int height);
    void setStripHeight(int stripHeight);
    int stripHeight() const { return view_.stripHeight(); }
    void setPixelFormat(PixelFormat format);
    void nextPage();
    void prevPage();
    void setPage(int idx);
    bool hasPageSwitcher() const;
    bool handleTap(int x, int y);
    // "home", "next", "prev" or "page:<name|index>"; false when it does nothing.
    bool runTapAction(const std::string &action);
    int pageCount() const { return view_.pageCount(); }
    int currentPage() const { return view_.currentPage(); }

    // Configured page refresh interval in milliseconds (default 1000, min 100).
    int getIntervalMs() const;

    // Wall-clock alignment helpers (aligns to gcd(stepMs, 1000) boundaries).
    static uint64_t nextAlignedWallMs(uint64_t nowWallMs, uint64_t stepMs);
    static uint64_t advanceAlignedWallMs(uint64_t nextRenderWallMs, uint64_t nowWallMs, uint64_t stepMs);

    // Non-blocking step: polls Home Assistant WebSocket updates and advances any
    // scheduled/in-flight node_exporter HTTP fetches.
    void step(uint64_t nowMs);
    void step() { step(platform_.nowMs()); }
    bool hasActiveWork() const;

    // Renders and returns the full framebuffer (for stripHeight == 0) using explicit app time:
    // - sampleSensors = true (periodic 1 Hz render): commits ready step data, updates cards,
    //   and immediately schedules the next data fetch for any card updated on this frame.
    // - sampleSensors = false (e.g. touch page switch): renders current state without advancing cadence.
    const Framebuffer &getFrame(uint64_t nowMs, std::time_t nowWallSec, bool sampleSensors = true);
    const Framebuffer &getFrame(bool sampleSensors = true, std::time_t nowWallSec = 0) {
        return getFrame(platform_.nowMs(), nowWallSec != 0 ? nowWallSec : platform_.nowWallSec(), sampleSensors);
    }

    // Low-RAM scanline / strip rendering API:
    // 1. Call beginFrame(nowMs, nowWallSec, sampleSensors) once per frame.
    // 2. Loop y in [0, height()) calling renderLine565(y)/renderLine32(y) or renderStrip(y, lines).
    void beginFrame(uint64_t nowMs, std::time_t nowWallSec, bool sampleSensors = true);
    void beginFrame(bool sampleSensors = true, std::time_t nowWallSec = 0) {
        beginFrame(platform_.nowMs(), nowWallSec != 0 ? nowWallSec : platform_.nowWallSec(), sampleSensors);
    }
    const Framebuffer &renderStrip(int y, int lineCount = 1);
    const uint16_t *renderLine565(int y) { return renderStrip(y, 1).data565(); }
    const uint32_t *renderLine32(int y) { return renderStrip(y, 1).data32(); }

    const Framebuffer &framebuffer() const { return view_.framebuffer(); }
    const uint32_t *pixels32() const { return view_.pixels32(); }
    const uint16_t *pixels565() const { return view_.pixels565(); }
    int width() const { return view_.width(); }
    int height() const { return view_.height(); }

    bool haConnected() const { return haProto_.isConnected(); }
    const std::string &haError() const { return haStatus_; }
    size_t exporterCount() const { return exporters_.size(); }
    bool hasLocalProvider() const { return localSys_ != nullptr; }

    struct ExporterDiag {
        std::string name;
        bool activeOnPage = false;
        uint32_t lastDurationMs = 0;
        uint32_t maxDurationMs = 0;
        uint32_t lastParseMs = 0;
        size_t lastBytes = 0;
        uint64_t pollCount = 0;
        uint64_t failCount = 0;
        uint64_t lastCompleteMs = 0;
        std::string lastError;
        // Phase breakdown of the last poll (answers "is it the host, the network or us?"):
        uint32_t lastConnectMs = 0;   // TCP/TLS connect; 0 when a keep-alive socket was reused
        uint32_t lastTtfbMs = 0;      // request written -> first response byte (host + RTT + our read latency)
        uint32_t lastBodyMs = 0;      // first byte -> response complete
        int32_t serverMs = -1;        // slowest host collector (node_scrape_collector_duration_seconds)
        std::string slowCollector;
        bool reusedKeepAlive = false;
        bool filtered = true;         // false => collect[] got HTTP 400, fell back to the full /metrics
        uint64_t kaAbortCount = 0;    // stalled keep-alive sockets abandoned + re-requested
        uint64_t slowPollCount = 0;   // polls slower than kSlowPollMs
        std::string lastSlowPoll;     // phase breakdown of the most recent slow poll
    };
    std::vector<ExporterDiag> exporterDiagnostics() const;

    struct PhotoDiag {
        bool enabled = false;
        bool activeOnPage = false;
        uint64_t okCount = 0;
        uint64_t failCount = 0;
        size_t lastBytes = 0;
        uint32_t lastFetchMs = 0;   // search + download
        uint32_t lastDecodeMs = 0;
        int srcW = 0, srcH = 0, outW = 0, outH = 0;
        std::string lastError;
    };
    PhotoDiag photoDiagnostics() const;

private:
    struct ExporterJob {
        NodeExporterTarget target;
        std::vector<std::string> filteredUrls;
        NodeExporterParser parser;
        Snapshot staged;
        KeyFilter interest;  // keys this exporter's cards read; staged only keeps these
        std::unique_ptr<ITcpTlsStream> stream;
        std::unique_ptr<ITcpTlsStream> keepAliveStream;
        std::string keepAliveUrl;
        HttpResponseParser http;
        ParsedUrl currentUrl;
        size_t urlIndex = 0;
        std::string txPending;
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
        std::string lastSlowCollector;
        uint64_t kaAbortCount = 0;
        uint64_t slowPollCount = 0;
        std::string lastSlowPoll;
        bool lastReused = false;
        uint64_t pollCount = 0;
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
        std::string lastError;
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

    struct PhotoJob {
        enum class Phase { Idle, Search, Fetch };
        Phase phase = Phase::Idle;
        bool enabled = false;
        bool activeOnPage = false;
        ParsedUrl base;
        std::string apiKeyHeader;
        std::unique_ptr<ITcpTlsStream> stream;
        HttpResponseParser http;
        ParsedUrl reqUrl;
        std::string tx;
        std::string body;
        bool bodyOverflow = false;
        bool bodyNoMem = false;               // heap had no block for the next body growth
        uint64_t startMs = 0;
        uint64_t deadlineMs = 0;
        uint64_t nextAttemptMs = 0;
        uint64_t shownAtMs = 0;
        Image565 shown;
        Image565 pending;
        bool hasPending = false;
        bool decodeQueued = false;            // downloaded JPEG in `body`, decoded at the next frame start
        std::vector<std::string> candidates;  // asset ids from the last random search, already filtered
        int consecutiveFails = 0;
        PhotoDiag diag;
    };

    void setupPhoto();
    void updatePhotoUsageForCurrentPage(uint64_t nowMs);
    void stepPhoto(uint64_t nowMs);
    void startPhotoRequest(uint64_t nowMs, bool search, const std::string &assetId = {});
    void photoFailed(uint64_t nowMs, const std::string &err);
    void onPhotoResponse(uint64_t nowMs);
    void decodeQueuedPhoto();
    void beginPhotoFrame(uint64_t nowMs);
    void setupExporters();
    void updateExporterUsageForCurrentPage(uint64_t nowMs);
    void setupHa();
    void setupPipeWire();
    void stepExporters(uint64_t nowMs);
    void stepHa(uint64_t nowMs);
    std::string resolveHaToken(const HomeAssistantConfig &ha) const;

    IPlatform &platform_;
    DashboardConfig config_;
    DashboardView view_;
    Snapshot snapshot_;
    std::unique_ptr<ILocalSysProvider> localSys_;
    std::unique_ptr<IPipeWireProvider> pipeWire_;

    std::vector<std::unique_ptr<ExporterJob>> exporters_;

    // Home Assistant WebSocket state
    HaProtocol haProto_;
    ParsedUrl haUrl_;
    std::unique_ptr<ITcpTlsStream> haStream_;
    WebSocketFramer haWs_;
    std::string haTxPending_;
    std::string haStatus_;
    bool haEnabled_ = false;
    bool haInitialDelay_ = false;
    uint64_t haNextReconnectMs_ = 0;
    uint64_t haConnectDeadlineMs_ = 0;  // connect through auth must finish by then; 0 = done
    uint64_t haPingSentMs_ = 0;         // a ping waits for any reply since then; 0 = none pending
    uint64_t haDownSinceMs_ = 0;        // when the connection was lost; 0 = connected (or never was)
    bool haStatesCleared_ = false;      // the stale states were already dropped for this outage
    uint64_t haNextPingMs_ = 0;
    uint32_t haReconnectDelayMs_ = 2000;

    PhotoJob photo_;

    uint64_t localSeq_ = 0;
    uint64_t pageFrameSeq_ = 0;
    bool hasLocalSample_ = false;
};

}  // namespace yad
