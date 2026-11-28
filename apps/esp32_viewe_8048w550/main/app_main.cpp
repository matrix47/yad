#include "yad/engine.hpp"
#include "esp32_platform.hpp"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#ifndef CONFIG_YAD_HOSTNAME
#define CONFIG_YAD_HOSTNAME "esp2"
#endif
#ifndef CONFIG_YAD_STRIP_LINES
#define CONFIG_YAD_STRIP_LINES 10
#endif

extern const uint8_t dashboard_json_start[] asm("_binary_dashboard_json_start");
extern const uint8_t dashboard_json_end[] asm("_binary_dashboard_json_end");

namespace {

static const char *TAG = "yad_viewe50";

// VIEWE UEDX80480050E-WB-A / WB-B native RGB565 panel dimensions & GPIO pinout
constexpr int kPanelW = 800;
constexpr int kPanelH = 480;
constexpr int kBounceLines = 10;

// Parallel RGB sync & control signals (ST7262)
constexpr int kLcdDe    = GPIO_NUM_40;
constexpr int kLcdVsync = GPIO_NUM_41;
constexpr int kLcdHsync = GPIO_NUM_39;
constexpr int kLcdPclk  = GPIO_NUM_42;
constexpr gpio_num_t kLcdBl = GPIO_NUM_2;

// 16-bit RGB565 data pins: B0..B4 (D0..D4), G0..G5 (D5..D10), R0..R4 (D11..D15)
constexpr int kLcdDataPins[16] = {
    GPIO_NUM_8,  GPIO_NUM_3,  GPIO_NUM_46, GPIO_NUM_9,  GPIO_NUM_1,   // B0..B4
    GPIO_NUM_5,  GPIO_NUM_6,  GPIO_NUM_7,  GPIO_NUM_15, GPIO_NUM_16, GPIO_NUM_4,  // G0..G5
    GPIO_NUM_45, GPIO_NUM_48, GPIO_NUM_47, GPIO_NUM_21, GPIO_NUM_14,  // R0..R4
};

// GT911 capacitive touch I2C & active-low reset pins
constexpr gpio_num_t kTouchSda = GPIO_NUM_19;
constexpr gpio_num_t kTouchScl = GPIO_NUM_20;
constexpr gpio_num_t kTouchRst = GPIO_NUM_38;

static bool s_sntpStarted = false;
static volatile bool s_wifiHasIp = false;
static esp_lcd_touch_io_gt911_config_t s_gt911AddrCfg = {};

static void initBacklight(int pct) {
    ledc_timer_config_t timerCfg = {};
    timerCfg.speed_mode = LEDC_LOW_SPEED_MODE;
    timerCfg.duty_resolution = LEDC_TIMER_10_BIT;
    timerCfg.timer_num = LEDC_TIMER_0;
    timerCfg.freq_hz = 5000;
    timerCfg.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&timerCfg));

    const uint32_t clamped = static_cast<uint32_t>(std::clamp(pct, 5, 100));
    const uint32_t duty = (1023u * clamped) / 100u;

    ledc_channel_config_t chCfg = {};
    chCfg.gpio_num = kLcdBl;
    chCfg.speed_mode = LEDC_LOW_SPEED_MODE;
    chCfg.channel = LEDC_CHANNEL_0;
    chCfg.intr_type = LEDC_INTR_DISABLE;
    chCfg.timer_sel = LEDC_TIMER_0;
    chCfg.duty = duty;
    chCfg.hpoint = 0;
    ESP_ERROR_CHECK(ledc_channel_config(&chCfg));
}

static esp_lcd_panel_handle_t initDisplayPanel() {
    esp_lcd_rgb_panel_config_t panelCfg = {};
    panelCfg.clk_src = LCD_CLK_SRC_DEFAULT;
    panelCfg.timings.pclk_hz = static_cast<uint32_t>(CONFIG_YAD_RGB_PCLK_MHZ) * 1000u * 1000u;
    panelCfg.timings.h_res = kPanelW;
    panelCfg.timings.v_res = kPanelH;
    panelCfg.timings.hsync_pulse_width = 4;
    panelCfg.timings.hsync_back_porch = 16;
    panelCfg.timings.hsync_front_porch = 8;
    panelCfg.timings.vsync_pulse_width = 4;
    panelCfg.timings.vsync_back_porch = 4;
    panelCfg.timings.vsync_front_porch = 4;
    panelCfg.timings.flags.pclk_active_neg = 1;

    panelCfg.data_width = 16;
    panelCfg.bits_per_pixel = 16;
    panelCfg.num_fbs = 1;
    panelCfg.bounce_buffer_size_px = kPanelW * kBounceLines;
    panelCfg.dma_burst_size = 64;
    panelCfg.hsync_gpio_num = kLcdHsync;
    panelCfg.vsync_gpio_num = kLcdVsync;
    panelCfg.de_gpio_num = kLcdDe;
    panelCfg.pclk_gpio_num = kLcdPclk;
    panelCfg.disp_gpio_num = GPIO_NUM_NC;
    for (int i = 0; i < 16; ++i) {
        panelCfg.data_gpio_nums[i] = kLcdDataPins[i];
    }
    panelCfg.flags.fb_in_psram = 1;

    esp_lcd_panel_handle_t panel = nullptr;
    ESP_ERROR_CHECK(esp_lcd_new_rgb_panel(&panelCfg, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));

    initBacklight(CONFIG_YAD_BACKLIGHT_PCT);
    ESP_LOGI(TAG, "RGB565 panel initialized (%dx%d @ %d MHz, BL GPIO%d=%d%%)",
             kPanelW, kPanelH, CONFIG_YAD_RGB_PCLK_MHZ,
             static_cast<int>(kLcdBl), CONFIG_YAD_BACKLIGHT_PCT);
    return panel;
}

static esp_lcd_touch_handle_t initTouchPanel() {
    // Release GT911 active-low reset (GPIO 38 / CTP-RST on UEDX80480050E-WB-A/B) before probing I2C.
    gpio_config_t rstCfg = {};
    rstCfg.pin_bit_mask = (1ULL << kTouchRst);
    rstCfg.mode = GPIO_MODE_OUTPUT;
    rstCfg.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK(gpio_config(&rstCfg));
    gpio_set_level(kTouchRst, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(kTouchRst, 1);
    vTaskDelay(pdMS_TO_TICKS(60));

    i2c_master_bus_config_t i2cCfg = {};
    i2cCfg.i2c_port = I2C_NUM_0;
    i2cCfg.sda_io_num = kTouchSda;
    i2cCfg.scl_io_num = kTouchScl;
    i2cCfg.clk_source = I2C_CLK_SRC_DEFAULT;
    i2cCfg.glitch_ignore_cnt = 7;
    i2cCfg.flags.enable_internal_pullup = true;

    i2c_master_bus_handle_t i2cBus = nullptr;
    if (i2c_new_master_bus(&i2cCfg, &i2cBus) != ESP_OK) {
        ESP_LOGW(TAG, "I2C bus init failed; touch disabled");
        return nullptr;
    }

    // GT911 uses 0x5D or 0x14 depending on INT strap level at power-on (varies between WB-A and WB-B).
    uint8_t detectedAddr = 0;
    for (uint8_t cand : {uint8_t{ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS},
                         uint8_t{ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP}}) {
        if (i2c_master_probe(i2cBus, cand, 100) == ESP_OK) {
            detectedAddr = cand;
            break;
        }
    }
    if (detectedAddr == 0) {
        ESP_LOGW(TAG, "GT911 did not ACK 0x5D or 0x14; touch disabled");
        return nullptr;
    }
    ESP_LOGI(TAG, "GT911 detected at I2C 0x%02X", detectedAddr);

    esp_lcd_panel_io_handle_t tpIo = nullptr;
    esp_lcd_panel_io_i2c_config_t tpIoCfg = {};
    tpIoCfg.dev_addr = detectedAddr;
    tpIoCfg.control_phase_bytes = 1;
    tpIoCfg.dc_bit_offset = 0;
    tpIoCfg.lcd_cmd_bits = 16;
    tpIoCfg.flags.disable_control_phase = 1;
    tpIoCfg.scl_speed_hz = 400000;
    if (esp_lcd_new_panel_io_i2c(i2cBus, &tpIoCfg, &tpIo) != ESP_OK) {
        ESP_LOGW(TAG, "GT911 panel IO init failed; touch disabled");
        return nullptr;
    }

    s_gt911AddrCfg.dev_addr = detectedAddr;

    esp_lcd_touch_config_t tpCfg = {};
    tpCfg.x_max = kPanelW;
    tpCfg.y_max = kPanelH;
    tpCfg.rst_gpio_num = GPIO_NUM_NC;
    tpCfg.int_gpio_num = GPIO_NUM_NC;
    tpCfg.driver_data = &s_gt911AddrCfg;

    esp_lcd_touch_handle_t tp = nullptr;
    if (esp_lcd_touch_new_i2c_gt911(tpIo, &tpCfg, &tp) != ESP_OK) {
        ESP_LOGW(TAG, "GT911 driver init failed; touch disabled");
        return nullptr;
    }
    return tp;
}

static void wifiEventHandler(void * /*arg*/,
                             esp_event_base_t eventBase,
                             int32_t eventId,
                             void *eventData) {
    if (eventBase == WIFI_EVENT && eventId == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (eventBase == WIFI_EVENT && eventId == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifiHasIp = false;
        const auto *disc = static_cast<const wifi_event_sta_disconnected_t *>(eventData);
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%d rssi=%d); reconnecting...",
                 disc ? static_cast<int>(disc->reason) : -1, disc ? static_cast<int>(disc->rssi) : 0);
        esp_wifi_connect();
    } else if (eventBase == IP_EVENT && eventId == IP_EVENT_STA_GOT_IP) {
        auto *ev = static_cast<ip_event_got_ip_t *>(eventData);
        s_wifiHasIp = true;
        ESP_LOGI(TAG, "Wi-Fi IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        if (!s_sntpStarted) {
            esp_sntp_config_t sntpCfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_YAD_NTP_SERVER);
            if (esp_netif_sntp_init(&sntpCfg) == ESP_OK) {
                s_sntpStarted = true;
                ESP_LOGI(TAG, "SNTP started (%s)", CONFIG_YAD_NTP_SERVER);
            }
        }
    }
}

static void initWifiAndTime(const std::string &hostname) {
    setenv("TZ", CONFIG_YAD_TZ_STRING, 1);
    tzset();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *staNetif = esp_netif_create_default_wifi_sta();
    if (staNetif != nullptr && !hostname.empty()) {
        ESP_ERROR_CHECK(esp_netif_set_hostname(staNetif, hostname.c_str()));
        ESP_LOGI(TAG, "Hostname set to: %s", hostname.c_str());
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifiEventHandler, nullptr, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifiEventHandler, nullptr, nullptr));

    wifi_config_t wifiCfg = {};
    std::strncpy(reinterpret_cast<char *>(wifiCfg.sta.ssid),
                 CONFIG_YAD_WIFI_SSID, sizeof(wifiCfg.sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char *>(wifiCfg.sta.password),
                 CONFIG_YAD_WIFI_PASSWORD, sizeof(wifiCfg.sta.password) - 1);
    wifiCfg.sta.threshold.authmode =
        (std::strlen(CONFIG_YAD_WIFI_PASSWORD) == 0) ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    // Several APs broadcast this SSID (seen joining ch1 f6:9f.. and ch11 b2:8b..). The default fast scan
    // joins the first match it hears; scan every channel and take the strongest instead.
    wifiCfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wifiCfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifiCfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    if (std::strcmp(CONFIG_YAD_WIFI_SSID, "my-ssid") == 0 || std::strlen(CONFIG_YAD_WIFI_SSID) == 0) {
        ESP_LOGW(TAG, "Wi-Fi SSID is not configured; set it in `idf.py menuconfig` -> YAD Viewe 5.0\" 800x480 Configuration");
    }
}

// Render & flush an already-prepared frame in SRAM strips, pumping engine.step() periodically
// on the same single thread so TCP sockets never stall mid-frame. A full 800x480 frame takes
// ~210 ms; without pumping, every scrape that lands during a render waits for it to finish
// (and its bytes pile up against the 8.6 KB TCP window). Pumping every ~40 rows caps that at ~20 ms.
constexpr int kPumpEveryRows = 40;

static void flushPreparedFrame(esp_lcd_panel_handle_t panel,
                               yad::YadEngine &engine,
                               uint16_t *scratchBuf) {
    const int stepH = std::max(1, engine.stripHeight());
    int rowsSincePump = 0;
    auto pump = [&](int rows) {
        rowsSincePump += rows;
        if (rowsSincePump >= kPumpEveryRows) {
            rowsSincePump = 0;
            if (s_wifiHasIp) engine.step();
        }
    };

#if CONFIG_YAD_ORIENTATION_PORTRAIT
    if (stepH >= engine.height()) {
        const yad::Framebuffer &fb = engine.renderStrip(0, engine.height());
        if (s_wifiHasIp) engine.step();
        const uint16_t *src = fb.data565();
        if (!src) return;
        const int fbW = fb.width();
        for (int py = 0; py < kPanelH; ++py) {
            for (int px = 0; px < kPanelW; ++px) {
#if CONFIG_YAD_FLIP_180
                const int sx = (fbW - 1) - py;
                const int sy = px;
#else
                const int sx = py;
                const int sy = (kPanelW - 1) - px;
#endif
                scratchBuf[px] = src[sy * fbW + sx];
            }
            ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, py, kPanelW, py + 1, scratchBuf));
            pump(1);
        }
        return;
    }
    for (int ry = 0; ry < engine.height(); ++ry) {
        const uint16_t *row = engine.renderLine565(ry);
#if CONFIG_YAD_FLIP_180
        const int px = ry;
        for (int py = 0; py < kPanelH; ++py) {
            scratchBuf[py] = row[(kPanelH - 1) - py];
        }
#else
        const int px = (kPanelW - 1) - ry;
        std::memcpy(scratchBuf, row, kPanelH * sizeof(uint16_t));
#endif
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, px, 0, px + 1, kPanelH, scratchBuf));
        pump(1);
    }
#elif CONFIG_YAD_FLIP_180
    for (int y0 = 0; y0 < kPanelH; y0 += stepH) {
        const yad::Framebuffer &strip = engine.renderStrip(y0, stepH);
        const int rows = strip.stripHeight();
        for (int sy = 0; sy < rows; ++sy) {
            const uint16_t *srcRow = strip.data565() + static_cast<size_t>(sy) * kPanelW;
            for (int px = 0; px < kPanelW; ++px) {
                scratchBuf[px] = srcRow[(kPanelW - 1) - px];
            }
            const int py = (kPanelH - 1) - (strip.stripY() + sy);
            ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, py, kPanelW, py + 1, scratchBuf));
        }
        pump(rows);
    }
#else
    (void)scratchBuf;
    for (int y0 = 0; y0 < kPanelH; y0 += stepH) {
        const yad::Framebuffer &strip = engine.renderStrip(y0, stepH);
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(
            panel, 0, strip.stripY(), kPanelW, strip.stripY() + strip.stripHeight(), strip.data565()));
        pump(strip.stripHeight());
    }
#endif
}

static bool parseEmbeddedConfig(yad::DashboardConfig &out, std::string *err) {
    const auto *start = reinterpret_cast<const char *>(dashboard_json_start);
    const auto *end = reinterpret_cast<const char *>(dashboard_json_end);
    size_t len = (end > start) ? static_cast<size_t>(end - start) : 0;
    while (len > 0 && start[len - 1] == '\0') {
        --len;
    }
    return yad::DashboardConfig::loadFromJson(start, len, out, err);
}

#if CONFIG_YAD_ORIENTATION_PORTRAIT
constexpr int kRenderW = 480;
constexpr int kRenderH = 800;
#else
constexpr int kRenderW = 800;
constexpr int kRenderH = 480;
#endif

}  // namespace

extern "C" void app_main(void) {
    static yad::Esp32Platform platform;
    if (std::strlen(CONFIG_YAD_HA_TOKEN) > 0) {
        platform.setToken(CONFIG_YAD_HA_TOKEN);
    }

    static yad::YadEngine engine(platform, kRenderW, kRenderH, yad::PixelFormat::RGB565, CONFIG_YAD_STRIP_LINES);

    std::string hostname = CONFIG_YAD_HOSTNAME;
    {
        yad::DashboardConfig dashCfg;
        std::string cfgErr;
        if (!parseEmbeddedConfig(dashCfg, &cfgErr)) {
            ESP_LOGE(TAG, "Failed to parse embedded dashboard.json: %s", cfgErr.c_str());
        } else {
            if (!dashCfg.hostname.empty()) hostname = dashCfg.hostname;
            engine.setConfig(std::move(dashCfg));
            ESP_LOGI(TAG, "Dashboard config loaded (%d pages, %d exporters)",
                     engine.pageCount(), static_cast<int>(engine.exporterCount()));
        }
    }

    initWifiAndTime(hostname);

    esp_lcd_panel_handle_t panel = initDisplayPanel();

    auto *lineBuf = static_cast<uint16_t *>(
        heap_caps_malloc(kPanelW * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    assert(lineBuf != nullptr);
    std::fill_n(lineBuf, kPanelW, uint16_t{0});
    for (int py = 0; py < kPanelH; ++py) {
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, py, kPanelW, py + 1, lineBuf));
    }

    esp_lcd_touch_handle_t touch = initTouchPanel();
    ESP_LOGI(TAG, "Touch status: %s", touch ? "ok" : "disabled");

    // Hard 1 Hz render metronome (1000 ms); wall-clock ticks +1s on every scheduled render
    // and resyncs automatically when SNTP jumps.
    constexpr uint64_t kRenderPeriodMs = 1000;
    uint64_t nextRenderMs = platform.nowMs();
    std::time_t renderWallSec = 0;
    uint64_t nextTouchPollMs = 0;
    uint64_t lastTouchMs = 0;
    uint64_t lastDiagLogMs = 0;
    uint32_t frameCount = 0;
    int touchErrStreak = 0;
    int lastTrackedPage = engine.currentPage();

    struct ChartCadenceTracker {
        uint64_t lastSeenPollCount = 0;
        uint64_t lastSeenFailCount = 0;
        uint64_t lastSeenSlowCount = 0;
        uint64_t lastChartFrameMs = 0;
        uint32_t updatesOnPage = 0;
    };
    std::vector<ChartCadenceTracker> trackers(engine.exporterCount());
    bool lastHaConnected = false;
    std::string lastHaErr;

    while (true) {
        const uint64_t nowMs = platform.nowMs();
        if (s_wifiHasIp) {
            engine.step(nowMs);
        }

        bool forceRender = false;

        if (touch != nullptr && nowMs >= nextTouchPollMs) {
            if (esp_lcd_touch_read_data(touch) == ESP_OK) {
                touchErrStreak = 0;
                nextTouchPollMs = nowMs + 25;
                esp_lcd_touch_point_data_t pt = {};
                uint8_t cnt = 0;
                const bool pressed = (esp_lcd_touch_get_data(touch, &pt, &cnt, 1) == ESP_OK) && cnt > 0;
                if (pressed && (nowMs - lastTouchMs) >= 260) {
                    lastTouchMs = nowMs;
                    int tx = static_cast<int>(pt.x);
                    int ty = static_cast<int>(pt.y);
#if CONFIG_YAD_FLIP_180
                    tx = (kPanelW - 1) - tx;
                    ty = (kPanelH - 1) - ty;
#endif
#if CONFIG_YAD_ORIENTATION_PORTRAIT
                    const int rx = ty;
                    const int ry = (kRenderH - 1) - tx;
#else
                    const int rx = tx;
                    const int ry = ty;
#endif
                    ESP_LOGI(TAG, "Touch tap at (%d, %d)", rx, ry);
                    if (engine.handleTap(rx, ry)) {
                        forceRender = true;
                    } else if (!engine.hasPageSwitcher() && engine.pageCount() > 1) {
                        if (rx < kRenderW / 2) engine.prevPage();
                        else engine.nextPage();
                        forceRender = true;
                    }
                }
            } else {
                ++touchErrStreak;
                nextTouchPollMs = nowMs + (touchErrStreak >= 5 ? 1000 : 100);
            }
        }

        if (engine.currentPage() != lastTrackedPage) {
            lastTrackedPage = engine.currentPage();
            const auto diags = engine.exporterDiagnostics();
            for (size_t i = 0; i < trackers.size() && i < diags.size(); ++i) {
                trackers[i].lastSeenPollCount = diags[i].pollCount;
                trackers[i].lastChartFrameMs = 0;
                trackers[i].updatesOnPage = 0;
            }
            ESP_LOGI(TAG, "Switched to page %d/%d", lastTrackedPage + 1, engine.pageCount());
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
                if (frameNowMs >= nextRenderMs + kRenderPeriodMs) {
                    nextRenderMs = frameNowMs + kRenderPeriodMs;
                }
            } else if (renderWallSec == 0) {
                renderWallSec = platform.nowWallSec();
            }

            engine.beginFrame(frameNowMs, renderWallSec, scheduledTick);
            flushPreparedFrame(panel, engine, lineBuf);
            const uint64_t renderMs = platform.nowMs() - frameNowMs;

            if (scheduledTick) {
                ++frameCount;
                if (frameCount == 1) {
                    ESP_LOGI(TAG, "First frame flushed (%dx%d strip=%d, render_ms=%llu, ha=%d)",
                             engine.width(), engine.height(), engine.stripHeight(),
                             static_cast<unsigned long long>(renderMs), engine.haConnected() ? 1 : 0);
                    ESP_LOGI(TAG, "Heap: internal free=%u largest=%u | psram free=%u",
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
                }

                const bool haNow = engine.haConnected();
                if (haNow != lastHaConnected || (!haNow && engine.haError() != lastHaErr)) {
                    lastHaConnected = haNow;
                    lastHaErr = engine.haError();
                    ESP_LOGI(TAG, "[ha] connected=%d status=%s", haNow ? 1 : 0, lastHaErr.c_str());
                }

                const auto diags = engine.exporterDiagnostics();
                for (size_t i = 0; i < diags.size() && i < trackers.size(); ++i) {
                    const auto &d = diags[i];
                    auto &tr = trackers[i];
                    if (d.failCount != tr.lastSeenFailCount) {
                        tr.lastSeenFailCount = d.failCount;
                        ESP_LOGW(TAG, "[fail %s] fails=%llu dur=%u ms err=%s",
                                 d.name.c_str(),
                                 static_cast<unsigned long long>(d.failCount),
                                 static_cast<unsigned>(d.lastDurationMs),
                                 d.lastError.c_str());
                    }
                    if (d.slowPollCount != tr.lastSeenSlowCount) {
                        tr.lastSeenSlowCount = d.slowPollCount;
                        ESP_LOGW(TAG, "[slow %s] #%llu %s", d.name.c_str(),
                                 static_cast<unsigned long long>(d.slowPollCount), d.lastSlowPoll.c_str());
                    }
                    if (!d.activeOnPage || d.pollCount == tr.lastSeenPollCount) continue;
                    const uint64_t chartDt = (tr.lastChartFrameMs > 0) ? (frameNowMs - tr.lastChartFrameMs) : 0;
                    const uint64_t ageMs = (frameNowMs >= d.lastCompleteMs) ? (frameNowMs - d.lastCompleteMs) : 0;
                    tr.lastSeenPollCount = d.pollCount;
                    tr.lastChartFrameMs = frameNowMs;
                    ++tr.updatesOnPage;

                    if (tr.updatesOnPage <= 3) {
                        ESP_LOGI(TAG, "[poll %s] #%llu scrape=%u ms (gz=%u ms, %u B) ready_lead=%llu ms chart_dt=%llu ms",
                                 d.name.c_str(), static_cast<unsigned long long>(d.pollCount),
                                 static_cast<unsigned>(d.lastDurationMs),
                                 static_cast<unsigned>(d.lastParseMs),
                                 static_cast<unsigned>(d.lastBytes),
                                 static_cast<unsigned long long>(ageMs),
                                 static_cast<unsigned long long>(chartDt));
                    } else if (chartDt < 1500 || chartDt > 2500 || d.lastDurationMs > 800) {
                        ESP_LOGW(TAG, "[cadence %s] chart_dt=%llu ms scrape=%u ms (gz=%u ms, max=%u ms, fails=%llu) ready_lead=%llu ms render=%llu ms",
                                 d.name.c_str(), static_cast<unsigned long long>(chartDt),
                                 static_cast<unsigned>(d.lastDurationMs),
                                 static_cast<unsigned>(d.lastParseMs),
                                 static_cast<unsigned>(d.maxDurationMs),
                                 static_cast<unsigned long long>(d.failCount),
                                 static_cast<unsigned long long>(ageMs),
                                 static_cast<unsigned long long>(renderMs));
                    }
                }

                if (frameNowMs - lastDiagLogMs >= 10000) {
                    lastDiagLogMs = frameNowMs;
                    std::string summary;
                    for (const auto &d : diags) {
                        if (!d.activeOnPage) continue;
                        char item[80];
                        std::snprintf(item, sizeof(item), " %s=%u(gz%u)/%ums(f=%llu)",
                                      d.name.c_str(),
                                      static_cast<unsigned>(d.lastDurationMs),
                                      static_cast<unsigned>(d.lastParseMs),
                                      static_cast<unsigned>(d.maxDurationMs),
                                      static_cast<unsigned long long>(d.failCount));
                        summary += item;
                    }
                    // Live link quality: if a stall coincides with rssi dropping (or ch/bssid changing),
                    // it's the radio, not the code or the hosts.
                    wifi_ap_record_t apInfo = {};
                    const bool haveAp = (esp_wifi_sta_get_ap_info(&apInfo) == ESP_OK);
                    ESP_LOGI(TAG, "[wifi] rssi=%d ch=%d bssid=%02x:%02x:%02x:%02x:%02x:%02x",
                             haveAp ? static_cast<int>(apInfo.rssi) : 0, haveAp ? apInfo.primary : 0,
                             apInfo.bssid[0], apInfo.bssid[1], apInfo.bssid[2],
                             apInfo.bssid[3], apInfo.bssid[4], apInfo.bssid[5]);
                    ESP_LOGI(TAG, "[diag p%d] render=%llu ms ha=%d sram=%u/%u |%s",
                             lastTrackedPage + 1,
                             static_cast<unsigned long long>(renderMs),
                             engine.haConnected() ? 1 : 0,
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                             summary.c_str());
                    if (const auto pd = engine.photoDiagnostics(); pd.enabled && pd.activeOnPage) {
                        ESP_LOGI(TAG, "[photo] ok=%llu fail=%llu %dx%d->%dx%d %uB fetch=%u decode=%u ms psram_free=%u%s%s",
                                 static_cast<unsigned long long>(pd.okCount),
                                 static_cast<unsigned long long>(pd.failCount), pd.srcW, pd.srcH, pd.outW, pd.outH,
                                 static_cast<unsigned>(pd.lastBytes), static_cast<unsigned>(pd.lastFetchMs),
                                 static_cast<unsigned>(pd.lastDecodeMs),
                                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                                 pd.lastError.empty() ? "" : " err=", pd.lastError.c_str());
                    }
                    // Where the scrape time goes: conn (0 = keep-alive), ttfb = request->first byte,
                    // srv = slowest collector on the host itself. ttfb >> srv => network/ESP, not the host.
                    for (const auto &d : diags) {
                        if (!d.activeOnPage) continue;
                        ESP_LOGI(TAG, "[timing %s] total=%u conn=%u%s ttfb=%u srv=%d(%s) body=%u gz=%u ms %uB%s ka_abort=%llu%s%s",
                                 d.name.c_str(),
                                 static_cast<unsigned>(d.lastDurationMs),
                                 static_cast<unsigned>(d.lastConnectMs),
                                 d.reusedKeepAlive ? "(ka)" : "",
                                 static_cast<unsigned>(d.lastTtfbMs),
                                 static_cast<int>(d.serverMs),
                                 d.slowCollector.empty() ? "-" : d.slowCollector.c_str(),
                                 static_cast<unsigned>(d.lastBodyMs),
                                 static_cast<unsigned>(d.lastParseMs),
                                 static_cast<unsigned>(d.lastBytes),
                                 d.filtered ? "" : " UNFILTERED(collect[] rejected)",
                                 static_cast<unsigned long long>(d.kaAbortCount),
                                 d.lastError.empty() ? "" : " err=",
                                 d.lastError.c_str());
                    }
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS((s_wifiHasIp && engine.hasActiveWork()) ? 1 : 10));
    }
}
