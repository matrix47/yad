#include "yad/engine.hpp"

#include <algorithm>
#include <charconv>
#include <numeric>

namespace yad {

YadEngine::YadEngine(IPlatform &platform, int width, int height, PixelFormat format, int stripHeight)
    : platform_(platform), view_(width, height, format, stripHeight, platform.pixelAllocator()) {
    localSys_ = platform_.createLocalSysProvider();
}

YadEngine::YadEngine(IPlatform &platform, Framebuffer &fb) : platform_(platform), view_(fb) {
    localSys_ = platform_.createLocalSysProvider();
}

YadEngine::~YadEngine() {
    view_.setPipeWireProvider(nullptr);
    ha_.close();
    exporters_.close();
}

void YadEngine::resize(int width, int height) { view_.resize(width, height); }
void YadEngine::setStripHeight(int stripHeight) { view_.setStripHeight(stripHeight); }
void YadEngine::setPixelFormat(PixelFormat format) { view_.setPixelFormat(format); }

void YadEngine::updatePageUsage() {
    exporters_.updatePageUsage(streams_, config_, view_.currentPage(), suspended_, localSys_ != nullptr,
                               platform_.nowMs());
}

void YadEngine::nextPage() {
    view_.nextPage();
    updatePageUsage();
}

void YadEngine::prevPage() {
    view_.prevPage();
    updatePageUsage();
}

void YadEngine::setPage(int idx) {
    view_.setPage(idx);
    updatePageUsage();
}

bool YadEngine::hasPageSwitcher() const { return view_.hasPageSwitcher(); }

bool YadEngine::handleTap(int x, int y) {
    const DashboardView::TapResult tap = view_.hitTest(x, y);
    switch (tap.kind) {
        case DashboardView::TapResult::Kind::Page:
            setPage(tap.page);
            return true;
        case DashboardView::TapResult::Kind::PipeWireReset:
            if (pipeWire_) pipeWire_->resetErrors(tap.pwOut, tap.pwIn);
            return true;
        case DashboardView::TapResult::Kind::Action:
            if (runTapAction(tap.action)) return true;
            break;
        case DashboardView::TapResult::Kind::None:
            break;
    }
    if (config_.pages.empty()) return false;
    const int idx = std::clamp(view_.currentPage(), 0, static_cast<int>(config_.pages.size()) - 1);
    return runTapAction(config_.pages[idx].tapAction);
}

bool YadEngine::runTapAction(std::string_view action) {
    if (action.empty()) return false;
    if (action == "home") setPage(0);
    else if (action == "next") nextPage();
    else if (action == "prev") prevPage();
    else if (action.substr(0, 5) == "page:") {
        // "page:<name>" (case-insensitive) or "page:<index>"
        const std::string_view target = trimView(action.substr(5));
        size_t index = config_.pages.size();
        const auto [end, err] = std::from_chars(target.data(), target.data() + target.size(), index);
        if (err != std::errc() || end != target.data() + target.size()) index = config_.pages.size();
        for (size_t i = 0; i < config_.pages.size(); ++i) {
            if (i == index || equalsNoCase(trimView(config_.pages[i].name), target)) {
                setPage(static_cast<int>(i));
                return true;
            }
        }
        return false;
    } else if (action.substr(0, 4) == "app:") {
        // App names are lower case; a longer name than any app's matches none.
        const std::string_view name = trimView(action.substr(4));
        if (name.empty() || !appRequest_.trySet(name)) return false;
        for (size_t i = 0; appRequest_.s[i] != '\0'; ++i) appRequest_.s[i] = lowerAscii(appRequest_.s[i]);
        return true;
    } else {
        return false;
    }
    return true;
}

TextBuf<32> YadEngine::takeAppRequest() {
    TextBuf<32> out = appRequest_;
    appRequest_.clear();
    return out;
}

void YadEngine::setSuspended(bool suspended) {
    if (suspended == suspended_) return;
    suspended_ = suspended;
    updatePageUsage();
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
    // Only the keys the cards read are kept: in the snapshot, each exporter's staged results and
    // the Home Assistant states.
    snapshot_.useKeys(view_.keyTable());
    ha_.useKeys(view_.keyTable());
    exporters_.configure(platform_, streams_, config_, view_.keyTable(), localSys_.get(),
                         view_.currentPage(), suspended_);
    ha_.configure(platform_, streams_, config_, exporters_.count() > 0);
    // Each exporter holds one stream at most (a request's, or an idle keep-alive one), HA one.
    streams_.fill(platform_, exporters_.count() + (ha_.isEnabled() ? 1 : 0));
    setupPipeWire();
    hasLocalSample_ = false;
}

void YadEngine::setupPipeWire() {
    bool needPipeWire = false;
    for (const auto &page : config_.pages) {
        for (const auto &row : page.rows) {
            for (const auto &col : row.columns) {
                if (equalsNoCase(trimView(col.cardType), "pipewire_errors")) {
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

bool YadEngine::hasActiveWork() const { return exporters_.hasActiveWork(platform_.nowMs()); }

void YadEngine::step(uint64_t nowMs) {
    ha_.step(platform_, streams_, nowMs, snapshot_);
    exporters_.step(platform_, streams_, getIntervalMs(), localSys_ != nullptr, snapshot_);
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
        exporters_.commitFrame(nowMs, getIntervalMs(), localSys_ != nullptr, snapshot_);
    }

    ha_.mergeIntoSnapshot(snapshot_);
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
