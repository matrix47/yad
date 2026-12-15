#include "yad/engine.hpp"
#include "yad_immich/photo_frame.hpp"
#include "esp32_platform.hpp"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp32_app.hpp"
#include "esp32_wifi.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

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

// Generated from dashboard.json at build time (cmake/yad_dashboard.cmake); its pages stay in flash.
namespace yad {
extern const GeneratedDashboard kGeneratedDashboard;
}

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

// Render & flush an already-prepared frame in SRAM strips, pumping the network (pumpStep) periodically
// on the same single thread so TCP sockets never stall mid-frame. A full 800x480 frame takes
// ~210 ms; without pumping, every scrape that lands during a render waits for it to finish
// (and its bytes pile up against the 8.6 KB TCP window). Pumping every ~40 rows caps that at ~20 ms.
constexpr int kPumpEveryRows = 40;

static void flushPreparedFrame(esp_lcd_panel_handle_t panel,
                               yad::IScreen &screen,
                               uint16_t *scratchBuf) {
    const int stepH = std::max(1, screen.stripHeight());
    int rowsSincePump = 0;
    auto pump = [&](int rows) {
        rowsSincePump += rows;
        if (rowsSincePump >= kPumpEveryRows) {
            rowsSincePump = 0;
            yad::esp32app::pumpStep();
        }
    };

#if CONFIG_YAD_ORIENTATION_PORTRAIT
    if (stepH >= screen.height()) {
        const yad::Framebuffer &fb = screen.renderStrip(0, screen.height());
        yad::esp32app::pumpStep();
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
    for (int ry = 0; ry < screen.height(); ++ry) {
        const uint16_t *row = screen.renderLine565(ry);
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
        const yad::Framebuffer &strip = screen.renderStrip(y0, stepH);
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
        const yad::Framebuffer &strip = screen.renderStrip(y0, stepH);
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(
            panel, 0, strip.stripY(), kPanelW, strip.stripY() + strip.stripHeight(), strip.data565()));
        pump(strip.stripHeight());
    }
#endif
}

#if CONFIG_YAD_ORIENTATION_PORTRAIT
constexpr int kRenderW = 480;
constexpr int kRenderH = 800;
#else
constexpr int kRenderW = 800;
constexpr int kRenderH = 480;
#endif

}  // namespace

static esp_lcd_panel_handle_t s_panel = nullptr;
static uint16_t *s_lineBuf = nullptr;
static esp_lcd_touch_handle_t s_touch = nullptr;

extern "C" void app_main(void) {
    static yad::esp32app::Board b;
    b.tag = TAG;
    b.renderW = kRenderW;
    b.renderH = kRenderH;
    b.engineStripLines = CONFIG_YAD_STRIP_LINES;
    b.defaultHostname = CONFIG_YAD_HOSTNAME;
    b.haToken = CONFIG_YAD_HA_TOKEN;
    // The Immich photo frame (extras/immich): a page switcher "links" tab "photos=app:photos"
    // switches to it, a tap on the photo switches back.
    b.env.emplace_back("IMMICH_API_KEY", CONFIG_YAD_IMMICH_API_KEY);
    b.apps.push_back({"photos", [](const yad::esp32app::ScreenAppContext &c) {
                          return yad::immich::createPhotoFrame(c.platform, c.width, c.height, c.stripLines,
                                                               c.settingsJson);
                      }});
    b.wifi.networks = {{CONFIG_YAD_WIFI_SSID, CONFIG_YAD_WIFI_PASSWORD},
                       {CONFIG_YAD_WIFI_SSID2, CONFIG_YAD_WIFI_PASSWORD2}};
    b.wifi.ntpServer = CONFIG_YAD_NTP_SERVER;
    b.wifi.tz = CONFIG_YAD_TZ_STRING;

    b.initDisplay = [] {
        s_panel = initDisplayPanel();
        s_lineBuf = static_cast<uint16_t *>(
            heap_caps_malloc(kPanelW * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        assert(s_lineBuf != nullptr);
        std::fill_n(s_lineBuf, kPanelW, uint16_t{0});
        for (int py = 0; py < kPanelH; ++py) {
            ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(s_panel, 0, py, kPanelW, py + 1, s_lineBuf));
        }
    };
    b.initInput = [] {
        s_touch = initTouchPanel();
        return s_touch != nullptr;
    };
    b.readTouch = [](bool &pressed, int &x, int &y) {
        if (esp_lcd_touch_read_data(s_touch) != ESP_OK) return false;
        esp_lcd_touch_point_data_t pt = {};
        uint8_t cnt = 0;
        pressed = (esp_lcd_touch_get_data(s_touch, &pt, &cnt, 1) == ESP_OK) && cnt > 0;
        int tx = static_cast<int>(pt.x);
        int ty = static_cast<int>(pt.y);
#if CONFIG_YAD_FLIP_180
        tx = (kPanelW - 1) - tx;
        ty = (kPanelH - 1) - ty;
#endif
#if CONFIG_YAD_ORIENTATION_PORTRAIT
        x = ty;
        y = (kRenderH - 1) - tx;
#else
        x = tx;
        y = ty;
#endif
        return true;
    };
    b.flushFrame = [](yad::IScreen &screen) { flushPreparedFrame(s_panel, screen, s_lineBuf); };

    yad::esp32app::run(b, yad::kGeneratedDashboard);
}
