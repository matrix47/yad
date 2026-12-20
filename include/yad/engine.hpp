#pragma once

#include "yad/config.hpp"
#include "yad/exporter_poller.hpp"
#include "yad/ha_client.hpp"
#include "yad/platform.hpp"
#include "yad/screen.hpp"
#include "yad/stream_pool.hpp"
#include "yad/text_buf.hpp"
#include "yad/view.hpp"
#include <memory>
#include <string>

namespace yad {

class YadEngine : public IScreen {
public:
    using ExporterDiag = yad::ExporterDiag;

    // stripHeight == 0 allocates the full width*height framebuffer (default).
    // stripHeight > 0 allocates only width*min(height, stripHeight) rows in RAM for
    // per-line (stripHeight=1) or per-strip rendering via beginFrame() + renderStrip()/renderLine*().
    YadEngine(IPlatform &platform,
              int width = 320,
              int height = 240,
              PixelFormat format = PixelFormat::RGB32,
              int stripHeight = 0);
    // Uses a caller-owned framebuffer (e.g. a shared strip buffer handed to IScreenApps too).
    YadEngine(IPlatform &platform, Framebuffer &fb);
    ~YadEngine() override;

    bool loadConfigFromJson(const char *jsonData, size_t jsonLen, std::string *error = nullptr);
    bool loadConfigFromJson(const std::string &jsonText, std::string *error = nullptr);
    bool loadConfigFromFile(const std::string &path, std::string *error = nullptr);
    void setConfig(DashboardConfig config);
    const DashboardConfig &config() const { return config_; }

    void resize(int width, int height);
    void setStripHeight(int stripHeight);
    int stripHeight() const override { return view_.stripHeight(); }
    void setPixelFormat(PixelFormat format);
    void nextPage();
    void prevPage();
    void setPage(int idx);
    bool hasPageSwitcher() const;
    bool handleTap(int x, int y);
    // "home", "next", "prev", "page:<name|index>" or "app:<name>"; false when it does nothing.
    bool runTapAction(std::string_view action);
    // The app an "app:<name>" tap action asked for ("" = none), and clears the request. The device
    // decides what that app is (see IScreenApp); yad itself only passes the name on.
    TextBuf<32> takeAppRequest();
    // While suspended (another app is on screen) the engine keeps its data, its page state and the
    // Home Assistant link, and polls no node_exporter.
    void setSuspended(bool suspended);
    bool suspended() const { return suspended_; }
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
    void beginFrame(uint64_t nowMs, std::time_t nowWallSec, bool sampleSensors = true) override;
    void beginFrame(bool sampleSensors = true, std::time_t nowWallSec = 0) {
        beginFrame(platform_.nowMs(), nowWallSec != 0 ? nowWallSec : platform_.nowWallSec(), sampleSensors);
    }
    const Framebuffer &renderStrip(int y, int lineCount = 1) override;
    const uint16_t *renderLine565(int y) { return renderStrip(y, 1).data565(); }
    const uint32_t *renderLine32(int y) { return renderStrip(y, 1).data32(); }

    const Framebuffer &framebuffer() const { return view_.framebuffer(); }
    const uint32_t *pixels32() const { return view_.pixels32(); }
    const uint16_t *pixels565() const { return view_.pixels565(); }
    int width() const override { return view_.width(); }
    int height() const override { return view_.height(); }

    bool haConnected() const { return ha_.isConnected(); }
    size_t haLargestMessage() const { return ha_.largestMessage(); }  // bytes
    const char *haError() const { return ha_.lastError(); }           // "" for none
    size_t exporterCount() const { return exporters_.count(); }
    bool hasLocalProvider() const { return localSys_ != nullptr; }
    ExporterDiag exporterDiagnostics(size_t index) const { return exporters_.diagnostics(index); }

private:
    void setupPipeWire();
    void updatePageUsage();

    IPlatform &platform_;
    DashboardConfig config_;
    DashboardView view_;
    Snapshot snapshot_;
    std::unique_ptr<ILocalSysProvider> localSys_;
    std::unique_ptr<IPipeWireProvider> pipeWire_;

    StreamPool streams_;
    ExporterPoller exporters_;
    HaClient ha_;

    bool suspended_ = false;
    TextBuf<32> appRequest_;

    uint64_t localSeq_ = 0;
    bool hasLocalSample_ = false;
};

}  // namespace yad
