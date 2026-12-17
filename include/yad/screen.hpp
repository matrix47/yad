#pragma once

#include "yad/fb.hpp"
#include "yad/text_buf.hpp"
#include <cstdint>
#include <ctime>

namespace yad {

// Something that renders full screens in strips: the yad dashboard (YadEngine), or another
// full-screen app a device can switch to (see IScreenApp). Board display code pushes any of them
// to the panel the same way.
class IScreen {
public:
    virtual ~IScreen() = default;

    virtual int width() const = 0;
    virtual int height() const = 0;
    // Rows rendered per renderStrip() call at most (== height() for a full framebuffer).
    virtual int stripHeight() const = 0;

    // Once per frame, before the strips.
    virtual void beginFrame(uint64_t nowMs, std::time_t nowWallSec, bool sampleSensors) = 0;
    virtual const Framebuffer &renderStrip(int y, int lineCount) = 0;
    const uint16_t *renderLine565(int y) { return renderStrip(y, 1).data565(); }
};

// A full-screen app beside the dashboard (e.g. the Immich photo frame in extras/immich). A yad tap
// action "app:<name>" asks the device to switch to it; the app asks to switch back.
//
// A device creates its apps once, at startup, where they reserve all the memory they will use;
// switching to an app and back allocates nothing.
class IScreenApp : public IScreen {
public:
    using DiagText = TextBuf<224>;

    // The app goes on screen / off screen. Only an app on screen is stepped and rendered.
    virtual void enter(uint64_t nowMs) = 0;
    virtual void leave() = 0;
    // Non-blocking: advances the app's network work.
    virtual void step(uint64_t nowMs) = 0;
    virtual bool hasActiveWork() const = 0;
    // A tap at (x, y). Returns true to leave the app and go back to the dashboard.
    virtual bool onTap(int x, int y) = 0;
    // One line for the periodic device log; left empty = nothing to log.
    virtual void diagnostics(DiagText &out) const { out.clear(); }
};

}  // namespace yad
