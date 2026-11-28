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

#ifndef CONFIG_YAD_HOSTNAME
#define CONFIG_YAD_HOSTNAME "esp2"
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
    panelCfg.sram_trans_align = 4;
    panelCfg.psram_trans_align = 64;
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
        ESP_LOGW(TAG, "Wi-Fi disconnected; reconnecting...");
        esp_wifi_connect();
    } else if (eventBase == IP_EVENT && eventId == IP_EVENT_STA_GOT_IP) {
        auto *ev = static_cast<ip_event_got_ip_t *>(eventData);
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

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifiCfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    if (std::strcmp(CONFIG_YAD_WIFI_SSID, "my-ssid") == 0 || std::strlen(CONFIG_YAD_WIFI_SSID) == 0) {
        ESP_LOGW(TAG, "Wi-Fi SSID is not configured; set it in `idf.py menuconfig` -> YAD Viewe 5.0\" 800x480 Configuration");
    }
}

static void flushFramebuffer(esp_lcd_panel_handle_t panel,
                             const yad::Framebuffer &fb,
                             uint16_t *lineBuf) {
    const uint16_t *src = fb.data565();
    if (!src) return;

#if CONFIG_YAD_ORIENTATION_PORTRAIT
    const int fbW = fb.width();   // 480
    for (int py = 0; py < kPanelH; ++py) {
        for (int px = 0; px < kPanelW; ++px) {
#if CONFIG_YAD_FLIP_180
            const int sx = (fbW - 1) - py;
            const int sy = px;
#else
            const int sx = py;
            const int sy = (kPanelW - 1) - px;
#endif
            lineBuf[px] = src[sy * fbW + sx];
        }
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, py, kPanelW, py + 1, lineBuf));
    }
#elif CONFIG_YAD_FLIP_180
    for (int py = 0; py < kPanelH; ++py) {
        const uint16_t *srcRow = src + (kPanelH - 1 - py) * kPanelW;
        for (int px = 0; px < kPanelW; ++px) {
            lineBuf[px] = srcRow[kPanelW - 1 - px];
        }
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, py, kPanelW, py + 1, lineBuf));
    }
#else
    (void)lineBuf;
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, 0, kPanelW, kPanelH, src));
#endif
}

static std::string loadEmbeddedConfig() {
    std::string json(reinterpret_cast<const char *>(dashboard_json_start),
                     reinterpret_cast<const char *>(dashboard_json_end));
    while (!json.empty() && json.back() == '\0') {
        json.pop_back();
    }
    return json;
}

}  // namespace

extern "C" void app_main(void) {
    yad::DashboardConfig dashCfg;
    std::string cfgErr;
    const bool cfgOk = yad::DashboardConfig::loadFromJson(loadEmbeddedConfig(), dashCfg, &cfgErr);
    const std::string hostname = !dashCfg.hostname.empty() ? dashCfg.hostname : std::string(CONFIG_YAD_HOSTNAME);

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

    yad::Esp32Platform platform;
    if (std::strlen(CONFIG_YAD_HA_TOKEN) > 0) {
        platform.setToken(CONFIG_YAD_HA_TOKEN);
    }

#if CONFIG_YAD_ORIENTATION_PORTRAIT
    constexpr int kRenderW = 480;
    constexpr int kRenderH = 800;
#else
    constexpr int kRenderW = 800;
    constexpr int kRenderH = 480;
#endif

    yad::YadEngine engine(platform, kRenderW, kRenderH, yad::PixelFormat::RGB565);

    if (!cfgOk) {
        ESP_LOGE(TAG, "Failed to parse embedded dashboard.json: %s", cfgErr.c_str());
    } else {
        engine.setConfig(dashCfg);
        ESP_LOGI(TAG, "Dashboard config loaded (%d pages, %d exporters)",
                 engine.pageCount(), static_cast<int>(engine.exporterCount()));
    }

    uint64_t nextRenderMs = 0;
    uint64_t nextTouchPollMs = 0;
    uint64_t lastTouchMs = 0;
    uint32_t frameCount = 0;
    int touchErrStreak = 0;

    while (true) {
        engine.step();

        const uint64_t nowMs = platform.nowMs();
        bool forceRender = false;

        if (touch != nullptr && nowMs >= nextTouchPollMs) {
            if (esp_lcd_touch_read_data(touch) == ESP_OK) {
                touchErrStreak = 0;
                nextTouchPollMs = nowMs + 40;
                esp_lcd_touch_point_data_t pt = {};
                uint8_t cnt = 0;
                const bool pressed = (esp_lcd_touch_get_data(touch, &pt, &cnt, 1) == ESP_OK) && cnt > 0;
                if (pressed && (nowMs - lastTouchMs) >= 300) {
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

        if (forceRender) {
            const auto &fb = engine.getFrame(false, platform.nowWallSec());
            flushFramebuffer(panel, fb, lineBuf);
        } else if (nowMs >= nextRenderMs) {
            const auto &fb = engine.getFrame(true, platform.nowWallSec());
            flushFramebuffer(panel, fb, lineBuf);
            ++frameCount;
            if (frameCount == 1) {
                ESP_LOGI(TAG, "First frame flushed (%dx%d, ha=%d)",
                         fb.width(), fb.height(), engine.haConnected() ? 1 : 0);
                ESP_LOGI(TAG, "Heap: internal free=%u largest=%u | psram free=%u",
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
            }
            nextRenderMs = nowMs + static_cast<uint64_t>(engine.getIntervalMs());
        }

        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
