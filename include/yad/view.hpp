#pragma once

#include "yad/arena.hpp"
#include "yad/config.hpp"
#include "yad/fb.hpp"
#include "yad/types.hpp"
#include <ctime>
#include <memory>
#include <vector>

namespace yad {

class IPipeWireProvider;
struct CardState;  // one card of the current page (view.cpp)

class DashboardView {
public:
    DashboardView(int width = 320,
                  int height = 240,
                  PixelFormat format = PixelFormat::RGB32,
                  int stripHeight = 0);
    ~DashboardView();

    void resize(int width, int height);
    void setStripHeight(int stripHeight);
    int stripHeight() const { return fb_.bufferHeight(); }
    void setPixelFormat(PixelFormat format);
    PixelFormat pixelFormat() const { return fb_.format(); }
    int width() const { return fb_.width(); }
    int height() const { return fb_.height(); }

    void setConfig(const DashboardConfig &config);
    void setConfigRef(const DashboardConfig *config);
    // The snapshot keys the config's cards read (all pages), built when the config is set. A
    // snapshot using this table is read by key id; any other snapshot is read by key name.
    std::shared_ptr<const KeyTable> keyTable() const { return keys_; }
    // Bytes reserved for the current page's cards: what the biggest page needs.
    size_t pageArenaBytes() const { return arenaBytes_; }
    const DashboardConfig &config() const { return activeConfig_ ? *activeConfig_ : ownedConfig_; }

    int pageCount() const { return static_cast<int>(config().pages.size()); }
    int currentPage() const { return currentPage_; }
    void setPage(int index);
    void nextPage();
    void prevPage();
    bool hasPageSwitcher() const;

    // Live PipeWire profiler error monitor for "pipewire_errors" cards (owned by the caller).
    void setPipeWireProvider(IPipeWireProvider *pw) { pipeWire_ = pw; }
    int hitTestPageSwitcher(int x, int y) const;
    // The tap action of a page switcher "links" tab under (x, y), or "".
    std::string hitTestPageSwitcherLink(int x, int y) const;
    // The "tap_action" of the card under (x, y), or "" when it has none.
    std::string hitTestTapAction(int x, int y) const;
    bool hitTestPipeWireErrors(int x, int y, std::string &outMatch, std::string &inMatch) const;

    // Full-frame render (requires stripHeight == 0 or >= height).
    void render(const Snapshot &snapshot, uint64_t nowMs, std::time_t nowWallSec = 0);

    // Low-RAM scanline / strip rendering:
    // 1. Call prepareFrame() once per frame to latch wall time and advance card state/graphs.
    // 2. Call renderStrip(snapshot, y, lineCount) for each scanline (lineCount=1) or strip.
    void prepareFrame(const Snapshot &snapshot, uint64_t nowMs, std::time_t nowWallSec = 0);
    void renderStrip(const Snapshot &snapshot, int y, int lineCount = 1);

    const Framebuffer &framebuffer() const { return fb_; }
    const uint32_t *pixels32() const { return fb_.data32(); }
    const uint16_t *pixels565() const { return fb_.data565(); }

    // Frees the page's card state and the framebuffer while something else is on screen; nothing
    // may be rendered until restore(), which allocates them again.
    void release();
    void restore();

private:
    void rebuildPage();
    // Builds `page` into the arena; with `collect`, adds the keys its cards read to it.
    void buildPage(int page, KeyTable *collect);
    // Collects the config's keys (collectKeys) and sizes the arena for its biggest page.
    void prepareConfig(bool collectKeys);
    Span<CardState *> cards() const { return Span<CardState *>(cards_, cardCount_); }

    DashboardConfig ownedConfig_;
    const DashboardConfig *activeConfig_ = &ownedConfig_;
    int currentPage_ = 0;
    std::tm frameTm_{};
    Framebuffer fb_;
    std::shared_ptr<KeyTable> keys_;
    // The current page's cards and everything they hold, rebuilt on a page switch. Sized when the
    // config is set, so building a page allocates nothing.
    Arena arena_;
    size_t arenaBytes_ = 0;
    CardState **cards_ = nullptr;
    size_t cardCount_ = 0;
    bool released_ = false;
    IPipeWireProvider *pipeWire_ = nullptr;
};

}  // namespace yad
