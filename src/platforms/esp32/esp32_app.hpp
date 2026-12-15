#pragma once

// Shared ESP32 app runner: build-time generated dashboard config, engine, Wi-Fi, 1 Hz wall-clock-aligned
// render loop, input -> page navigation, switching to other full-screen apps (Board::apps), and
// diagnostics logging. Boards supply only their hardware: display bring-up, frame flushing, and
// touch/button reading.

#include "esp32_wifi.hpp"
#include "yad/engine.hpp"
#include "yad/screen.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace yad {
namespace esp32app {

enum class Nav { None, Next, Prev };

// What a full-screen app gets when it starts.
struct ScreenAppContext {
    IPlatform &platform;
    int width;
    int height;
    int stripLines;                 // Board::engineStripLines: the same strip budget as the dashboard
    std::string_view settingsJson;  // the dashboard config's top-level settings, as JSON
};

// A full-screen app beside the dashboard, started by a yad tap action "app:<name>". It is created
// when the dashboard switches to it and destroyed when it switches back; meanwhile the dashboard
// is suspended (keeps its data and Home Assistant link, frees its page state and framebuffer).
struct ScreenAppFactory {
    std::string name;  // lower case, as in "app:<name>"
    std::function<std::unique_ptr<IScreenApp>(const ScreenAppContext &)> create;
};

struct Board {
    const char *tag = "yad";
    int renderW = 320;
    int renderH = 240;
    int engineStripLines = 0;          // 0 = full framebuffer
    const char *defaultHostname = "yad";
    const char *haToken = "";
    std::vector<std::pair<std::string, std::string>> env;  // extra resolveEnv() values, e.g. API keys
    std::vector<ScreenAppFactory> apps;
    esp32wifi::Options wifi;           // hostname/logTag are filled in by run()
    bool displayBeforeWifi = false;    // bring the panel up before Wi-Fi (scarce-SRAM boards)
    int idleDelayMs = 10;              // loop delay when there is no network work in flight

    // Panel bring-up, including clearing it. Required.
    std::function<void()> initDisplay;
    // Touch/button bring-up after Wi-Fi start. Optional; return false if input is unavailable.
    std::function<bool()> initInput;
    // Render the prepared frame (beginFrame already called) and push it to the panel. The screen
    // is the dashboard or the app on screen. Call pumpStep() every few strips so sockets are
    // serviced during long renders.
    std::function<void(IScreen &)> flushFrame;

    // Input, either of:
    // - readTouch: one raw read in render coordinates. Return false on a bus error.
    std::function<bool(bool &pressed, int &x, int &y)> readTouch;
    // - pollButton: called every loop; return Next/Prev when a gesture completed.
    std::function<Nav(uint64_t nowMs)> pollButton;
};

// Services the network while Wi-Fi is up (for use inside flushFrame): the dashboard's, and the
// app's while one is on screen.
void pumpStep();

// Never returns.
[[noreturn]] void run(Board &board, const GeneratedDashboard &dashboard);

}  // namespace esp32app
}  // namespace yad
