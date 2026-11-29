#include "yad/engine.hpp"
#include "esp32_platform.hpp"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "driver/touch_pad.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "esp32_wifi.hpp"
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
#define CONFIG_YAD_HOSTNAME "esp3"
#endif

extern const uint8_t dashboard_json_start[] asm("_binary_dashboard_json_start");
extern const uint8_t dashboard_json_end[] asm("_binary_dashboard_json_end");

namespace {

static const char *TAG = "yad_nmtv";

// NM-TV-154 (1.54" 240x240 ST7789 SPI + GPIO 32 top capacitive touch button)
constexpr int kPanelW = 240;
constexpr int kPanelH = 240;
constexpr int kStripLines = CONFIG_YAD_STRIP_LINES;

constexpr spi_host_device_t kSpiHost = SPI2_HOST;
constexpr int kPinSclk   = GPIO_NUM_18;
constexpr int kPinMosi   = GPIO_NUM_23;
constexpr int kPinCs     = GPIO_NUM_5;
constexpr int kPinDc     = GPIO_NUM_16;
constexpr int kPinRst    = GPIO_NUM_17;
constexpr gpio_num_t kPinBl     = GPIO_NUM_19;
constexpr gpio_num_t kPinLcdPwr = GPIO_NUM_21;  // Active-LOW TFT rail switch on NM-TV-154
constexpr touch_pad_t kTouchPad = TOUCH_PAD_NUM9;  // GPIO 32

static uint16_t s_touchBaseline = 0;

static void initBacklight(int pct) {
    ledc_timer_config_t timerCfg = {};
    timerCfg.speed_mode = LEDC_LOW_SPEED_MODE;
    timerCfg.duty_resolution = LEDC_TIMER_10_BIT;
    timerCfg.timer_num = LEDC_TIMER_0;
    timerCfg.freq_hz = 5000;
    timerCfg.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&timerCfg));

    const uint32_t clamped = static_cast<uint32_t>(std::clamp(pct, 5, 100));
    uint32_t duty = (1023u * clamped) / 100u;
#if CONFIG_YAD_BL_ACTIVE_LOW
    duty = 1023u - duty;
#endif

    ledc_channel_config_t chCfg = {};
    chCfg.gpio_num = kPinBl;
    chCfg.speed_mode = LEDC_LOW_SPEED_MODE;
    chCfg.channel = LEDC_CHANNEL_0;
    chCfg.intr_type = LEDC_INTR_DISABLE;
    chCfg.timer_sel = LEDC_TIMER_0;
    chCfg.duty = duty;
    chCfg.hpoint = 0;
    ESP_ERROR_CHECK(ledc_channel_config(&chCfg));
}

static esp_lcd_panel_handle_t initDisplayPanel() {
    // Enable TFT power rail on NM-TV-154 (GPIO 21 active-low MOSFET switch)
    gpio_config_t pwrCfg = {};
    pwrCfg.pin_bit_mask = (1ULL << kPinLcdPwr);
    pwrCfg.mode = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&pwrCfg));
    gpio_set_level(kPinLcdPwr, 0);
    vTaskDelay(pdMS_TO_TICKS(25));

    spi_bus_config_t busCfg = {};
    busCfg.sclk_io_num = kPinSclk;
    busCfg.mosi_io_num = kPinMosi;
    busCfg.miso_io_num = -1;
    busCfg.quadwp_io_num = -1;
    busCfg.quadhd_io_num = -1;
    busCfg.max_transfer_sz = kPanelW * kStripLines * static_cast<int>(sizeof(uint16_t));
    ESP_ERROR_CHECK(spi_bus_initialize(kSpiHost, &busCfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t ioHandle = nullptr;
    esp_lcd_panel_io_spi_config_t ioCfg = {};
    ioCfg.dc_gpio_num = kPinDc;
    ioCfg.cs_gpio_num = kPinCs;
    ioCfg.pclk_hz = CONFIG_YAD_SPI_PCLK_MHZ * 1000 * 1000;
    ioCfg.lcd_cmd_bits = 8;
    ioCfg.lcd_param_bits = 8;
    ioCfg.spi_mode = 0;
    ioCfg.trans_queue_depth = 4;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(
        static_cast<esp_lcd_spi_bus_handle_t>(kSpiHost), &ioCfg, &ioHandle));

    esp_lcd_panel_handle_t panel = nullptr;
    esp_lcd_panel_dev_config_t panelCfg = {};
    panelCfg.reset_gpio_num = kPinRst;
    panelCfg.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    panelCfg.bits_per_pixel = 16;
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(ioHandle, &panelCfg, &panel));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, true));
#if CONFIG_YAD_FLIP_180
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel, true, true));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel, 0, 80));
#else
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel, false, false));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel, 0, 0));
#endif
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));

    initBacklight(CONFIG_YAD_BACKLIGHT_PCT);
    ESP_LOGI(TAG, "ST7789 initialized (%dx%d @ %d MHz, strip=%d lines = %u B)",
             kPanelW, kPanelH, CONFIG_YAD_SPI_PCLK_MHZ, kStripLines,
             static_cast<unsigned>(kPanelW * kStripLines * sizeof(uint16_t)));
    return panel;
}

static bool initTouchButton() {
    if (touch_pad_init() != ESP_OK) {
        ESP_LOGW(TAG, "touch_pad_init failed; button disabled");
        return false;
    }
    touch_pad_set_voltage(TOUCH_HVOLT_2V7, TOUCH_LVOLT_0V5, TOUCH_HVOLT_ATTEN_1V);
    if (touch_pad_config(kTouchPad, 0) != ESP_OK) {
        ESP_LOGW(TAG, "touch_pad_config(T9/GPIO32) failed; button disabled");
        return false;
    }
    touch_pad_filter_start(10);
    vTaskDelay(pdMS_TO_TICKS(80));

    uint32_t sum = 0;
    int valid = 0;
    for (int i = 0; i < 8; ++i) {
        uint16_t val = 0;
        if (touch_pad_read_filtered(kTouchPad, &val) == ESP_OK && val > 20) {
            sum += val;
            ++valid;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (valid == 0) {
        ESP_LOGW(TAG, "Touch pad T9 (GPIO32) baseline read 0; button disabled");
        return false;
    }
    s_touchBaseline = static_cast<uint16_t>(sum / static_cast<uint32_t>(valid));
    ESP_LOGI(TAG, "Top capacitive touch button calibrated (GPIO32/T9 baseline=%u)", s_touchBaseline);
    return true;
}

static void initWifiAndTime(const std::string &hostname) {
    yad::esp32wifi::Options o;
    o.hostname = hostname;
    o.networks = {{CONFIG_YAD_WIFI_SSID, CONFIG_YAD_WIFI_PASSWORD},
                  {CONFIG_YAD_WIFI_SSID2, CONFIG_YAD_WIFI_PASSWORD2}};
    o.ntpServer = CONFIG_YAD_NTP_SERVER;
    o.tz = CONFIG_YAD_TZ_STRING;
    o.logTag = TAG;
    yad::esp32wifi::start(o);
}

static void renderAndFlushStrips(esp_lcd_panel_handle_t panel,
                                 yad::YadEngine &engine,
                                 uint16_t *dmaBuf,
                                 bool sampleSensors,
                                 std::time_t nowWallSec) {
    engine.beginFrame(sampleSensors, nowWallSec);
    for (int y0 = 0; y0 < kPanelH; y0 += kStripLines) {
        const yad::Framebuffer &strip = engine.renderStrip(y0, kStripLines);
        const int rows = strip.stripHeight();
        const int pixels = kPanelW * rows;
        const uint16_t *src = strip.data565();
        // ST7789 over 8-bit SPI expects MSB-first (big-endian) RGB565.
        for (int i = 0; i < pixels; ++i) {
            dmaBuf[i] = __builtin_bswap16(src[i]);
        }
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, y0, kPanelW, y0 + rows, dmaBuf));
        // Keep sockets serviced mid-frame (same as esp1/esp2) so responses never wait out a render.
        if ((y0 / kStripLines) % 4 == 3) engine.step();
    }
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

}  // namespace

extern "C" void app_main(void) {
    esp_lcd_panel_handle_t panel = initDisplayPanel();

    // Single DMA-capable strip swap buffer (only 3.8 KB at 8 lines, or 480 B at 1 line!)
    auto *dmaBuf = static_cast<uint16_t *>(
        heap_caps_malloc(kPanelW * kStripLines * sizeof(uint16_t), MALLOC_CAP_DMA));
    assert(dmaBuf != nullptr);
    std::fill_n(dmaBuf, kPanelW * kStripLines, uint16_t{0});
    for (int y0 = 0; y0 < kPanelH; y0 += kStripLines) {
        const int y1 = std::min(kPanelH, y0 + kStripLines);
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, y0, kPanelW, y1, dmaBuf));
    }

    yad::Esp32Platform platform;
    if (std::strlen(CONFIG_YAD_HA_TOKEN) > 0) {
        platform.setToken(CONFIG_YAD_HA_TOKEN);
    }

    // Strip-mode YadEngine: allocates only 240 * kStripLines * 2 bytes in internal SRAM!
    yad::YadEngine engine(platform, kPanelW, kPanelH, yad::PixelFormat::RGB565, kStripLines);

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
    const bool hasTouch = initTouchButton();

    constexpr uint64_t kRenderPeriodMs = 1000;
    uint64_t nextRenderMs = platform.nowMs();
    std::time_t renderWallSec = 0;
    uint64_t nextTouchPollMs = 0;
    uint64_t pressStartMs = 0;
    bool isPressed = false;
    bool longHandled = false;
    uint32_t frameCount = 0;

    while (true) {
        const uint64_t nowMs = platform.nowMs();
        engine.step(nowMs);

        bool forceRender = false;

        if (hasTouch && nowMs >= nextTouchPollMs) {
            nextTouchPollMs = nowMs + 35;
            uint16_t val = 0;
            if (touch_pad_read_filtered(kTouchPad, &val) == ESP_OK && s_touchBaseline > 0) {
                const uint16_t pressThresh = static_cast<uint16_t>((s_touchBaseline * 78u) / 100u);
                const uint16_t releaseThresh = static_cast<uint16_t>((s_touchBaseline * 88u) / 100u);
                if (!isPressed && val < pressThresh) {
                    isPressed = true;
                    longHandled = false;
                    pressStartMs = nowMs;
                } else if (isPressed) {
                    if (!longHandled && (nowMs - pressStartMs) >= 650) {
                        longHandled = true;
                        engine.prevPage();
                        forceRender = true;
                        ESP_LOGI(TAG, "Touch long-press -> page %d/%d", engine.currentPage() + 1, engine.pageCount());
                    }
                    if (val > releaseThresh) {
                        if (!longHandled && (nowMs - pressStartMs) >= 40) {
                            engine.nextPage();
                            forceRender = true;
                            ESP_LOGI(TAG, "Touch tap -> page %d/%d", engine.currentPage() + 1, engine.pageCount());
                        }
                        isPressed = false;
                    }
                }
            }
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

            renderAndFlushStrips(panel, engine, dmaBuf, scheduledTick, renderWallSec);
            if (scheduledTick) {
                ++frameCount;
                if (frameCount == 1) {
                    ESP_LOGI(TAG, "First frame flushed (%dx%d strip=%d, ha=%d) | internal free=%u largest=%u",
                             engine.width(), engine.height(), engine.stripHeight(),
                             engine.haConnected() ? 1 : 0,
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(engine.hasActiveWork() ? 1 : 20));
    }
}
