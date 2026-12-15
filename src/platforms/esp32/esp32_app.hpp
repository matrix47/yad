#pragma once

// Shared ESP32 app runner: build-time generated dashboard config, engine, Wi-Fi, 1 Hz wall-clock-aligned
// render loop, input -> page navigation, and diagnostics logging. Boards supply only their
// hardware: display bring-up, frame flushing, and touch/button reading.

#include "esp32_wifi.hpp"
#include "yad/engine.hpp"

#include <cstdint>
#include <functional>

namespace yad {
namespace esp32app {

enum class Nav { None, Next, Prev };

struct Board {
    const char *tag = "yad";
    int renderW = 320;
    int renderH = 240;
    int engineStripLines = 0;          // 0 = full framebuffer
    const char *defaultHostname = "yad";
    const char *haToken = "";
    const char *immichApiKey = "";     // exposed as IMMICH_API_KEY
    esp32wifi::Options wifi;           // hostname/logTag are filled in by run()
    bool displayBeforeWifi = false;    // bring the panel up before Wi-Fi (scarce-SRAM boards)
    int idleDelayMs = 10;              // loop delay when there is no network work in flight

    // Panel bring-up, including clearing it. Required.
    std::function<void()> initDisplay;
    // Touch/button bring-up after Wi-Fi start. Optional; return false if input is unavailable.
    std::function<bool()> initInput;
    // Render the prepared frame (beginFrame already called) and push it to the panel.
    // Call pumpStep(engine) every few strips so sockets are serviced during long renders.
    std::function<void(YadEngine &)> flushFrame;

    // Input, either of:
    // - readTouch: one raw read in render coordinates. Return false on a bus error.
    std::function<bool(bool &pressed, int &x, int &y)> readTouch;
    // - pollButton: called every loop; return Next/Prev when a gesture completed.
    std::function<Nav(uint64_t nowMs)> pollButton;
};

// Services the network while Wi-Fi is up (for use inside flushFrame).
void pumpStep(YadEngine &engine);

// Never returns.
[[noreturn]] void run(Board &board, const GeneratedDashboard &dashboard);

}  // namespace esp32app
}  // namespace yad
