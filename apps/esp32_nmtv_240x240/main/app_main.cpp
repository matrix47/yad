#include "yad/engine.hpp"
#include "esp32_platform.hpp"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "driver/touch_pad.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp32_app.hpp"
#include "esp32_wifi.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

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
// Pins read from the NM-TV-154 factory firmware (NMMiner "NMTV154" board class):
// HSPI begin(sck=14, mosi=13) @ 40 MHz, DC=2, CS=15, no reset line, BL=19 (LEDC).
constexpr int kPinSclk   = GPIO_NUM_14;
constexpr int kPinMosi   = GPIO_NUM_13;
constexpr int kPinCs     = GPIO_NUM_15;
constexpr int kPinDc     = GPIO_NUM_2;
constexpr int kPinRst    = -1;  // not wired; esp_lcd falls back to a software reset (SWRESET)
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

// DMA strip swap buffers. esp_lcd_panel_draw_bitmap() only queues the SPI transfer, so a buffer
// must not be rewritten until its on_color_trans_done fires; s_freeBufs counts buffers not in
// flight. With two buffers the next strip renders while the previous one is still being sent.
static uint16_t *s_dmaBufs[2] = {nullptr, nullptr};
static int s_dmaBufCount = 0;
static int s_dmaBufNext = 0;
static SemaphoreHandle_t s_freeBufs = nullptr;

static bool IRAM_ATTR onColorTransDone(esp_lcd_panel_io_handle_t /*io*/,
                                       esp_lcd_panel_io_event_data_t * /*edata*/, void * /*ctx*/) {
    BaseType_t woken = pdFALSE;
    if (s_freeBufs) xSemaphoreGiveFromISR(s_freeBufs, &woken);
    return woken == pdTRUE;
}

static void initDmaBuffers() {
    const size_t bytes = static_cast<size_t>(kPanelW) * kStripLines * sizeof(uint16_t);
    for (auto &buf : s_dmaBufs) {
        buf = static_cast<uint16_t *>(heap_caps_malloc(bytes, MALLOC_CAP_DMA));
        if (!buf) break;
        ++s_dmaBufCount;
    }
    assert(s_dmaBufCount > 0);
    s_freeBufs = xSemaphoreCreateCounting(s_dmaBufCount, s_dmaBufCount);
    assert(s_freeBufs != nullptr);
}

// Waits until the next buffer's previous transfer has completed, then hands it out.
static uint16_t *acquireDmaBuf() {
    xSemaphoreTake(s_freeBufs, portMAX_DELAY);
    uint16_t *buf = s_dmaBufs[s_dmaBufNext];
    s_dmaBufNext = (s_dmaBufNext + 1) % s_dmaBufCount;
    return buf;
}

static esp_lcd_panel_handle_t initDisplayPanel() {
    // Enable TFT power rail on NM-TV-154 (GPIO 21 active-low MOSFET switch)
    gpio_config_t pwrCfg = {};
    pwrCfg.pin_bit_mask = (1ULL << kPinLcdPwr);
    pwrCfg.mode = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&pwrCfg));
    gpio_set_level(kPinLcdPwr, 0);
    vTaskDelay(pdMS_TO_TICKS(50));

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
    ioCfg.on_color_trans_done = onColorTransDone;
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

static void flushFrame(esp_lcd_panel_handle_t panel, yad::YadEngine &engine) {
    for (int y0 = 0; y0 < kPanelH; y0 += kStripLines) {
        const yad::Framebuffer &strip = engine.renderStrip(y0, kStripLines);
        const int rows = strip.stripHeight();
        const int pixels = kPanelW * rows;
        const uint16_t *src = strip.data565();
        uint16_t *dmaBuf = acquireDmaBuf();
        // ST7789 over 8-bit SPI expects MSB-first (big-endian) RGB565.
        for (int i = 0; i < pixels; ++i) {
            dmaBuf[i] = __builtin_bswap16(src[i]);
        }
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, y0, kPanelW, y0 + rows, dmaBuf));
        // Keep sockets serviced mid-frame (same as esp1/esp2) so responses never wait out a render.
        if ((y0 / kStripLines) % 4 == 3) yad::esp32app::pumpStep(engine);
    }
}

}  // namespace

static esp_lcd_panel_handle_t s_panel = nullptr;

extern "C" void app_main(void) {
    static yad::esp32app::Board b;
    b.tag = TAG;
    b.renderW = kPanelW;
    b.renderH = kPanelH;
    // Strip-mode engine: only 240 * kStripLines * 2 bytes of internal SRAM.
    b.engineStripLines = kStripLines;
    b.defaultHostname = CONFIG_YAD_HOSTNAME;
    b.haToken = CONFIG_YAD_HA_TOKEN;
    b.wifi.networks = {{CONFIG_YAD_WIFI_SSID, CONFIG_YAD_WIFI_PASSWORD},
                       {CONFIG_YAD_WIFI_SSID2, CONFIG_YAD_WIFI_PASSWORD2}};
    b.wifi.ntpServer = CONFIG_YAD_NTP_SERVER;
    b.wifi.tz = CONFIG_YAD_TZ_STRING;
    b.displayBeforeWifi = true;  // grab the DMA strip buffer before Wi-Fi takes internal SRAM (no PSRAM)
    b.idleDelayMs = 20;

    b.initDisplay = [] {
        // Two DMA-capable strip buffers (3.8 KB each at 8 lines), allocated before the panel IO so
        // the transfer-done callback always has a semaphore.
        initDmaBuffers();
        s_panel = initDisplayPanel();
        for (int y0 = 0; y0 < kPanelH; y0 += kStripLines) {
            const int y1 = std::min(kPanelH, y0 + kStripLines);
            uint16_t *buf = acquireDmaBuf();
            std::fill_n(buf, kPanelW * kStripLines, uint16_t{0});
            ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(s_panel, 0, y0, kPanelW, y1, buf));
        }
    };
    b.initInput = [] { return initTouchButton(); };
    // Top touch button: tap = next page, long-press (0.65 s) = previous page.
    b.pollButton = [](uint64_t nowMs) {
        static uint64_t nextPollMs = 0, pressStartMs = 0;
        static bool isPressed = false, longHandled = false;
        if (nowMs < nextPollMs) return yad::esp32app::Nav::None;
        nextPollMs = nowMs + 35;
        uint16_t val = 0;
        if (touch_pad_read_filtered(kTouchPad, &val) != ESP_OK || s_touchBaseline == 0) return yad::esp32app::Nav::None;
        const uint16_t pressThresh = static_cast<uint16_t>((s_touchBaseline * 78u) / 100u);
        const uint16_t releaseThresh = static_cast<uint16_t>((s_touchBaseline * 88u) / 100u);
        if (!isPressed && val < pressThresh) {
            isPressed = true;
            longHandled = false;
            pressStartMs = nowMs;
        } else if (isPressed) {
            if (!longHandled && (nowMs - pressStartMs) >= 650) {
                longHandled = true;
                return yad::esp32app::Nav::Prev;
            }
            if (val > releaseThresh) {
                isPressed = false;
                if (!longHandled && (nowMs - pressStartMs) >= 40) return yad::esp32app::Nav::Next;
            }
        }
        return yad::esp32app::Nav::None;
    };
    b.flushFrame = [](yad::YadEngine &engine) { flushFrame(s_panel, engine); };

    yad::esp32app::run(b, reinterpret_cast<const char *>(dashboard_json_start),
                       static_cast<size_t>(dashboard_json_end - dashboard_json_start));
}
