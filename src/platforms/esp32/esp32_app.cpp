#include "esp32_app.hpp"

#ifdef ESP_PLATFORM
#include "esp32_alloc_watch.hpp"
#include "esp32_platform.hpp"

#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace yad {
namespace esp32app {

namespace {
Esp32Platform *s_platform = nullptr;
YadEngine *s_engine = nullptr;
IScreenApp *s_app = nullptr;  // the app on screen, if any
}  // namespace

void pumpStep() {
    if (!esp32wifi::hasIp()) return;
    if (s_engine) s_engine->step();
    if (s_app && s_platform) s_app->step(s_platform->nowMs());
}

namespace {

// Logs the heap state when an allocation fails; on boards without PSRAM, internal-SRAM
// fragmentation is the usual cause of an abort() from operator new.
void onAllocFailed(size_t size, uint32_t caps, const char *fn) {
    esp_rom_printf("alloc failed: %u B caps=0x%x in %s | internal free=%u largest=%u | 8bit largest=%u\n",
                   static_cast<unsigned>(size), static_cast<unsigned>(caps), fn ? fn : "?",
                   static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                   static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                   static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
}

struct ChartCadenceTracker {
    uint64_t lastSeenPollCount = 0;
    uint64_t lastSeenFailCount = 0;
    uint64_t lastSeenSlowCount = 0;
    uint64_t lastChartFrameMs = 0;
    uint32_t updatesOnPage = 0;
};

class Diagnostics {
public:
    Diagnostics(const char *tag, YadEngine &engine) : tag_(tag), engine_(engine) {
        trackers_.resize(engine.exporterCount());
    }

    void onPageChanged(int page) {
        for (size_t i = 0; i < trackers_.size() && i < engine_.exporterCount(); ++i) {
            trackers_[i].lastSeenPollCount = engine_.exporterDiagnostics(i).pollCount;
            trackers_[i].lastChartFrameMs = 0;
            trackers_[i].updatesOnPage = 0;
        }
        ESP_LOGI(tag_, "Switched to page %d/%d", page + 1, engine_.pageCount());
    }

    void onScheduledFrame(uint64_t frameNowMs, uint64_t renderMs) {
        ++frameCount_;
        if (frameCount_ == 1) {
            ESP_LOGI(tag_, "First frame flushed (%dx%d strip=%d, render_ms=%llu, ha=%d)",
                     engine_.width(), engine_.height(), engine_.stripHeight(),
                     static_cast<unsigned long long>(renderMs), engine_.haConnected() ? 1 : 0);
            ESP_LOGI(tag_, "Heap: internal free=%u largest=%u | psram free=%u",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
        }

        const bool haNow = engine_.haConnected();
        if (haNow != lastHaConnected_ || (!haNow && lastHaErr_ != engine_.haError())) {
            lastHaConnected_ = haNow;
            lastHaErr_ = engine_.haError();
            ESP_LOGI(tag_, "[ha] connected=%d status=%s sram=%u/%u", haNow ? 1 : 0, lastHaErr_.c_str(),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        }

        const size_t count = std::min(engine_.exporterCount(), trackers_.size());
        for (size_t i = 0; i < count; ++i) {
            const YadEngine::ExporterDiag d = engine_.exporterDiagnostics(i);
            auto &tr = trackers_[i];
            if (d.failCount != tr.lastSeenFailCount) {
                tr.lastSeenFailCount = d.failCount;
                ESP_LOGW(tag_, "[fail %s] fails=%llu dur=%u ms err=%s", d.name,
                         static_cast<unsigned long long>(d.failCount), static_cast<unsigned>(d.lastDurationMs),
                         d.lastError);
            }
            if (d.slowPollCount != tr.lastSeenSlowCount) {
                tr.lastSeenSlowCount = d.slowPollCount;
                ESP_LOGW(tag_, "[slow %s] #%llu %s", d.name,
                         static_cast<unsigned long long>(d.slowPollCount), d.lastSlowPoll);
            }
            if (!d.activeOnPage || d.pollCount == tr.lastSeenPollCount) continue;
            const uint64_t chartDt = (tr.lastChartFrameMs > 0) ? (frameNowMs - tr.lastChartFrameMs) : 0;
            const uint64_t ageMs = (frameNowMs >= d.lastCompleteMs) ? (frameNowMs - d.lastCompleteMs) : 0;
            tr.lastSeenPollCount = d.pollCount;
            tr.lastChartFrameMs = frameNowMs;
            ++tr.updatesOnPage;
            if (tr.updatesOnPage <= 3) {
                ESP_LOGI(tag_, "[poll %s] #%llu scrape=%u ms (gz=%u ms, %u B) ready_lead=%llu ms chart_dt=%llu ms",
                         d.name, static_cast<unsigned long long>(d.pollCount),
                         static_cast<unsigned>(d.lastDurationMs), static_cast<unsigned>(d.lastParseMs),
                         static_cast<unsigned>(d.lastBytes), static_cast<unsigned long long>(ageMs),
                         static_cast<unsigned long long>(chartDt));
            } else if (chartDt < 1500 || chartDt > 2500 || d.lastDurationMs > 800) {
                ESP_LOGW(tag_, "[cadence %s] chart_dt=%llu ms scrape=%u ms (gz=%u ms, max=%u ms, fails=%llu) ready_lead=%llu ms render=%llu ms",
                         d.name, static_cast<unsigned long long>(chartDt),
                         static_cast<unsigned>(d.lastDurationMs), static_cast<unsigned>(d.lastParseMs),
                         static_cast<unsigned>(d.maxDurationMs), static_cast<unsigned long long>(d.failCount),
                         static_cast<unsigned long long>(ageMs), static_cast<unsigned long long>(renderMs));
            }
        }

        if (frameNowMs - lastDiagLogMs_ < 10000) return;
        lastDiagLogMs_ = frameNowMs;
        TextBuf<512> summary;
        for (size_t i = 0; i < count; ++i) {
            const YadEngine::ExporterDiag d = engine_.exporterDiagnostics(i);
            if (!d.activeOnPage) continue;
            summary.appendf(" %s=%u(gz%u)/%ums(f=%llu)", d.name,
                            static_cast<unsigned>(d.lastDurationMs), static_cast<unsigned>(d.lastParseMs),
                            static_cast<unsigned>(d.maxDurationMs), static_cast<unsigned long long>(d.failCount));
        }
        // Live link quality: if a stall coincides with rssi dropping (or ch/bssid changing),
        // it's the radio, not the code or the hosts.
        esp32wifi::Link link;
        esp32wifi::link(link);
        ESP_LOGI(tag_, "[wifi] ssid=%s rssi=%d ch=%d bssid=%02x:%02x:%02x:%02x:%02x:%02x",
                 esp32wifi::currentSsid(), link.rssi, link.channel, link.bssid[0], link.bssid[1], link.bssid[2],
                 link.bssid[3], link.bssid[4], link.bssid[5]);
        // stack_free: lowest free main-task stack seen so far (bytes); deep scrape/inflate paths
        // run from engine.step(), also mid-frame, so keep an eye on it.
        // ha_msg: the largest Home Assistant message so far (its receive buffer holds one).
        ESP_LOGI(tag_, "[diag p%d] render=%llu ms ha=%d ha_msg=%u sram=%u/%u stack_free=%u |%s", engine_.currentPage() + 1,
                 static_cast<unsigned long long>(renderMs), engine_.haConnected() ? 1 : 0,
                 static_cast<unsigned>(engine_.haLargestMessage()),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)), summary.c_str());
        esp32allocwatch::report(tag_);
        // Where the scrape time goes: conn (0 = keep-alive), ttfb = request->first byte,
        // srv = slowest collector on the host itself. ttfb >> srv => network/ESP, not the host.
        for (size_t i = 0; i < count; ++i) {
            const YadEngine::ExporterDiag d = engine_.exporterDiagnostics(i);
            if (!d.activeOnPage) continue;
            ESP_LOGI(tag_, "[timing %s] total=%u conn=%u%s ttfb=%u srv=%d(%s) body=%u gz=%u ms %uB%s ka_abort=%llu%s%s",
                     d.name, static_cast<unsigned>(d.lastDurationMs), static_cast<unsigned>(d.lastConnectMs),
                     d.reusedKeepAlive ? "(ka)" : "", static_cast<unsigned>(d.lastTtfbMs),
                     static_cast<int>(d.serverMs), d.slowCollector[0] ? d.slowCollector : "-",
                     static_cast<unsigned>(d.lastBodyMs), static_cast<unsigned>(d.lastParseMs),
                     static_cast<unsigned>(d.lastBytes), d.filtered ? "" : " UNFILTERED(collect[] rejected)",
                     static_cast<unsigned long long>(d.kaAbortCount), d.lastError[0] ? " err=" : "",
                     d.lastError);
        }
    }

private:
    const char *tag_;
    YadEngine &engine_;
    std::vector<ChartCadenceTracker> trackers_;
    uint32_t frameCount_ = 0;
    uint64_t lastDiagLogMs_ = 0;
    bool lastHaConnected_ = false;
    TextBuf<64> lastHaErr_;
};

}  // namespace

// Internal SRAM and PSRAM at an app switch: what the switch freed or took.
static void logHeap(const char *tag, const char *what, const char *name = "") {
    ESP_LOGI(tag, "[app] %s%s: internal free=%u largest=%u | psram free=%u largest=%u", what, name,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
}

void run(Board &b, const GeneratedDashboard &dashboard) {
    const char *TAG = b.tag;
    heap_caps_register_failed_alloc_callback(onAllocFailed);
    if (b.displayBeforeWifi && b.initDisplay) b.initDisplay();

    static Esp32Platform platform;
    s_platform = &platform;
    if (b.haToken && std::strlen(b.haToken) > 0) platform.setToken(b.haToken);
    for (const auto &kv : b.env) {
        if (!kv.second.empty()) platform.setEnv(kv.first, kv.second);
    }

    // Shared strip buffer owned here and lent to both YadEngine and any IScreenApp.
    static Framebuffer *fbPtr =
        new Framebuffer(b.renderW, b.renderH, PixelFormat::RGB565, b.engineStripLines, platform.pixelAllocator());
    Framebuffer &fb = *fbPtr;

    // Heap-allocated once: the engine is large and app_main's stack is small.
    static YadEngine *enginePtr = new YadEngine(platform, fb);
    YadEngine &engine = *enginePtr;
    s_engine = enginePtr;

    std::string hostname = b.defaultHostname ? b.defaultHostname : "";
    {
        DashboardConfig dashCfg;
        std::string cfgErr;
        if (!DashboardConfig::loadGenerated(dashboard, dashCfg, &cfgErr)) {
            ESP_LOGE(TAG, "Failed to load the dashboard config: %s", cfgErr.c_str());
        } else {
            if (!dashCfg.hostname.empty()) hostname = dashCfg.hostname;
            engine.setConfig(std::move(dashCfg));
            ESP_LOGI(TAG, "Dashboard config loaded (%d pages, %d exporters)", engine.pageCount(),
                     static_cast<int>(engine.exporterCount()));
        }
    }

    // Apps are created once, now: each reserves the memory it will use, so switching to one and
    // back allocates nothing.
    std::vector<std::unique_ptr<IScreenApp>> apps;
    apps.reserve(b.apps.size());
    {
        const ScreenAppContext ctx{platform, fb,
                                   std::string_view(dashboard.settingsJson, dashboard.settingsLen)};
        for (const auto &f : b.apps) {
            apps.push_back(f.create ? f.create(ctx) : nullptr);
            if (!apps.back()) ESP_LOGE(TAG, "[app] %s failed to start", f.name.c_str());
        }
        if (!b.apps.empty()) logHeap(TAG, "apps created");
    }

    b.wifi.hostname = hostname;
    b.wifi.logTag = TAG;
    esp32wifi::start(b.wifi);

    if (!b.displayBeforeWifi && b.initDisplay) b.initDisplay();
    const bool hasInput = b.initInput ? b.initInput() : false;
    ESP_LOGI(TAG, "Input status: %s", hasInput ? "ok" : "disabled");

    Diagnostics diag(TAG, engine);

    // The full-screen app on screen instead of the dashboard, if any.
    IScreenApp *app = nullptr;
    const char *appName = "";
    uint64_t lastAppDiagMs = 0;
    static IScreenApp::DiagText appDiag;
    const auto enterApp = [&](std::string_view name) {
        size_t idx = b.apps.size();
        for (size_t i = 0; i < b.apps.size(); ++i) {
            if (b.apps[i].name == name) idx = i;
        }
        if (idx == b.apps.size() || !apps[idx]) {
            ESP_LOGW(TAG, "[app] no app \"%.*s\" on this device", static_cast<int>(name.size()), name.data());
            return;
        }
        engine.setSuspended(true);
        app = apps[idx].get();
        appName = b.apps[idx].name.c_str();
        app->enter(platform.nowMs());
        s_app = app;
        lastAppDiagMs = 0;
        logHeap(TAG, "entered ", appName);
    };
    const auto leaveApp = [&]() {
        s_app = nullptr;
        app->leave();
        app = nullptr;
        engine.setSuspended(false);
        diag.onPageChanged(engine.currentPage());
        logHeap(TAG, "left ", appName);
        appName = "";
    };

    // Hard 1 Hz render metronome; wall-clock ticks +1 s on every scheduled render and resyncs
    // automatically when SNTP jumps.
    constexpr uint64_t kRenderPeriodMs = 1000;
    uint64_t nextRenderMs = platform.nowMs();
    std::time_t renderWallSec = 0;
    uint64_t nextTouchPollMs = 0;
    uint64_t lastTouchMs = 0;
    int touchErrStreak = 0;
    int lastPage = engine.currentPage();

    // A tap on the screen (true when the screen should be drawn again).
    const auto tap = [&](int x, int y) {
        if (app) {
            if (app->onTap(x, y)) leaveApp();
            return true;
        }
        if (engine.handleTap(x, y)) {
            if (const TextBuf<32> req = engine.takeAppRequest(); !req.empty()) enterApp(req.view());
            return true;
        }
        if (!engine.hasPageSwitcher() && engine.pageCount() > 1) {
            if (x < b.renderW / 2) engine.prevPage();
            else engine.nextPage();
            return true;
        }
        return false;
    };
#ifdef CONFIG_YAD_AUTO_TAP
    // Test: taps a grid over the screen, a point at a time, each sweep shifted a little, and
    // between those the top and bottom edges.
    constexpr int kTapCols = 8, kTapRows = 6;
    int autoTaps = 0;
    uint64_t nextAutoTapMs = platform.nowMs() + 20000;  // after the first scrapes
#endif

    // From here on this task should allocate nothing (connecting aside): count what it does.
    platform.prepareLoopTask();
    esp32allocwatch::start();
    while (true) {
        const uint64_t nowMs = platform.nowMs();
        if (esp32wifi::hasIp()) {
            engine.step(nowMs);
            if (app) app->step(nowMs);
        }

        bool forceRender = false;

#ifdef CONFIG_YAD_AUTO_TAP
        if (esp32wifi::hasIp() && nowMs >= nextAutoTapMs) {
            // Every other tap runs along the top and bottom edges, where page switchers sit.
            const int cellW = b.renderW / kTapCols, cellH = b.renderH / kTapRows;
            int x = 0, y = 0;
            if (autoTaps % 2 == 1) {
                const int edge = (autoTaps / 2) % (2 * kTapCols);
                x = (edge % kTapCols) * cellW + cellW / 2;
                y = (edge < kTapCols) ? b.renderH - 12 : 12;
            } else {
                const int cell = (autoTaps / 2) % (kTapCols * kTapRows);
                const int sweep = (autoTaps / 2) / (kTapCols * kTapRows);
                x = (cell % kTapCols) * cellW + (cellW / 2 + sweep * 7) % cellW;
                y = (cell / kTapCols) * cellH + (cellH / 2 + sweep * 5) % cellH;
            }
            ++autoTaps;
            ESP_LOGI(TAG, "[autotap] #%d at (%d, %d)%s%s", autoTaps, x, y, app ? " in app " : "", app ? appName : "");
            if (tap(x, y)) forceRender = true;
            // Stay in an app long enough for it to load and show something.
            nextAutoTapMs = nowMs + (app ? CONFIG_YAD_AUTO_TAP_APP_MS : CONFIG_YAD_AUTO_TAP_MS);
        }
#endif

        if (hasInput && b.readTouch && nowMs >= nextTouchPollMs) {
            bool pressed = false;
            int x = 0, y = 0;
            if (b.readTouch(pressed, x, y)) {
                touchErrStreak = 0;
                nextTouchPollMs = nowMs + 25;
                if (pressed && (nowMs - lastTouchMs) >= 260) {
                    lastTouchMs = nowMs;
                    ESP_LOGI(TAG, "Touch tap at (%d, %d)", x, y);
                    if (tap(x, y)) forceRender = true;
                }
            } else {
                ++touchErrStreak;
                nextTouchPollMs = nowMs + (touchErrStreak >= 5 ? 1000 : 100);
            }
        }
        if (hasInput && b.pollButton) {
            const Nav nav = b.pollButton(nowMs);
            if (nav != Nav::None) {
                if (app) leaveApp();  // any button gesture leaves an app
                else if (nav == Nav::Next) engine.nextPage();
                else engine.prevPage();
                forceRender = true;
            }
        }

        if (!app && engine.currentPage() != lastPage) {
            lastPage = engine.currentPage();
            diag.onPageChanged(lastPage);
        }

        const uint64_t frameNowMs = platform.nowMs();
        const bool scheduledTick = (frameNowMs >= nextRenderMs);
        if (forceRender || scheduledTick) {
            if (scheduledTick) {
                const std::time_t sysWall = platform.nowWallSec();
                if (renderWallSec == 0 || std::llabs(static_cast<long long>(sysWall - (renderWallSec + 1))) > 1) {
                    renderWallSec = sysWall;
                } else {
                    renderWallSec += 1;
                }
                nextRenderMs += kRenderPeriodMs;
                if (frameNowMs >= nextRenderMs + kRenderPeriodMs) nextRenderMs = frameNowMs + kRenderPeriodMs;
            } else if (renderWallSec == 0) {
                renderWallSec = platform.nowWallSec();
            }

            IScreen &screen = app ? static_cast<IScreen &>(*app) : static_cast<IScreen &>(engine);
            screen.beginFrame(frameNowMs, renderWallSec, scheduledTick);
            b.flushFrame(screen);
            const uint64_t renderMs = platform.nowMs() - frameNowMs;
            if (scheduledTick) {
                if (!app) {
                    diag.onScheduledFrame(frameNowMs, renderMs);
                } else if (frameNowMs - lastAppDiagMs >= 10000) {
                    lastAppDiagMs = frameNowMs;
                    app->diagnostics(appDiag);
                    ESP_LOGI(TAG, "[app %s] render=%llu ms ha=%d sram=%u/%u psram=%u/%u | %s", appName,
                             static_cast<unsigned long long>(renderMs), engine.haConnected() ? 1 : 0,
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)),
                             appDiag.c_str());
                    esp32allocwatch::report(TAG);
                }
            }
        }

        const bool busy = esp32wifi::hasIp() && (engine.hasActiveWork() || (app && app->hasActiveWork()));
        vTaskDelay(pdMS_TO_TICKS(busy ? 1 : b.idleDelayMs));
    }
}

}  // namespace esp32app
}  // namespace yad
#endif
