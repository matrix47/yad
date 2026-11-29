#include "yad/engine.hpp"
#include "esp32_platform.hpp"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_lcd_axs15231b.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

#ifndef CONFIG_YAD_HOSTNAME
#define CONFIG_YAD_HOSTNAME "esp1"
#endif
#ifndef CONFIG_YAD_STRIP_LINES
#define CONFIG_YAD_STRIP_LINES 24
#endif

extern const uint8_t dashboard_json_start[] asm("_binary_dashboard_json_start");
extern const uint8_t dashboard_json_end[] asm("_binary_dashboard_json_end");

namespace {

static const char *TAG = "yad_jc3248";

// Guition JC3248W535C native panel dimensions & GPIO pinout
constexpr int kPanelW = 320;
constexpr int kPanelH = 480;
#if CONFIG_YAD_ORIENTATION_LANDSCAPE
// AXS15231B QSPI omits RASET and requires sequential panel rows 0..480 (landscape X), so render full 480x320 buffer.
constexpr int kEngineStripH = 0;
constexpr int kStripH = 40;
#else
constexpr int kEngineStripH = CONFIG_YAD_STRIP_LINES;
constexpr int kStripH = (CONFIG_YAD_STRIP_LINES > 0 && CONFIG_YAD_STRIP_LINES <= 40) ? CONFIG_YAD_STRIP_LINES : 40;
#endif

constexpr gpio_num_t kLcdPclk = GPIO_NUM_47;
constexpr gpio_num_t kLcdCs   = GPIO_NUM_45;
constexpr gpio_num_t kLcdD0   = GPIO_NUM_21;
constexpr gpio_num_t kLcdD1   = GPIO_NUM_48;
constexpr gpio_num_t kLcdD2   = GPIO_NUM_40;
constexpr gpio_num_t kLcdD3   = GPIO_NUM_39;
constexpr gpio_num_t kLcdBl   = GPIO_NUM_1;

constexpr gpio_num_t kTouchSda = GPIO_NUM_4;
constexpr gpio_num_t kTouchScl = GPIO_NUM_8;

static SemaphoreHandle_t s_transDoneSem = nullptr;
static bool s_sntpStarted = false;
static volatile bool s_wifiHasIp = false;

static bool IRAM_ATTR onColorTransDone(esp_lcd_panel_io_handle_t /*io*/,
                                       esp_lcd_panel_io_event_data_t * /*edata*/,
                                       void *userCtx) {
    auto sem = static_cast<SemaphoreHandle_t>(userCtx);
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(sem, &woken);
    return woken == pdTRUE;
}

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

// Exact 32-command AXS15231B init table extracted from Guition JC3248W535C factory firmware (0x3c122f04).
static const uint8_t kCmdBB_Unlock[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5A, 0xA5};
static const uint8_t kCmdA0[]        = {0xC0, 0x10, 0x00, 0x02, 0x00, 0x00, 0x04, 0x3F, 0x20, 0x05, 0x3F, 0x3F, 0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t kCmdA2[]        = {0x30, 0x3C, 0x24, 0x14, 0xD0, 0x20, 0xFF, 0xE0, 0x40, 0x19, 0x80, 0x80, 0x80, 0x20, 0xF9, 0x10, 0x02, 0xFF, 0xFF, 0xF0, 0x90, 0x01, 0x32, 0xA0, 0x91, 0xE0, 0x20, 0x7F, 0xFF, 0x00, 0x5A};
static const uint8_t kCmdD0[]        = {0xE0, 0x40, 0x51, 0x24, 0x08, 0x05, 0x10, 0x01, 0x20, 0x15, 0x42, 0xC2, 0x22, 0x22, 0xAA, 0x03, 0x10, 0x12, 0x60, 0x14, 0x1E, 0x51, 0x15, 0x00, 0x8A, 0x20, 0x00, 0x03, 0x3A, 0x12};
static const uint8_t kCmdA3[]        = {0xA0, 0x06, 0xAA, 0x00, 0x08, 0x02, 0x0A, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x55, 0x55};
static const uint8_t kCmdC1[]        = {0x31, 0x04, 0x02, 0x02, 0x71, 0x05, 0x24, 0x55, 0x02, 0x00, 0x41, 0x00, 0x53, 0xFF, 0xFF, 0xFF, 0x4F, 0x52, 0x00, 0x4F, 0x52, 0x00, 0x45, 0x3B, 0x0B, 0x02, 0x0D, 0x00, 0xFF, 0x40};
static const uint8_t kCmdC3[]        = {0x00, 0x00, 0x00, 0x50, 0x03, 0x00, 0x00, 0x00, 0x01, 0x80, 0x01};
static const uint8_t kCmdC4[]        = {0x00, 0x24, 0x33, 0x80, 0x00, 0xEA, 0x64, 0x32, 0xC8, 0x64, 0xC8, 0x32, 0x90, 0x90, 0x11, 0x06, 0xDC, 0xFA, 0x00, 0x00, 0x80, 0xFE, 0x10, 0x10, 0x00, 0x0A, 0x0A, 0x44, 0x50};
static const uint8_t kCmdC5[]        = {0x18, 0x00, 0x00, 0x03, 0xFE, 0x3A, 0x4A, 0x20, 0x30, 0x10, 0x88, 0xDE, 0x0D, 0x08, 0x0F, 0x0F, 0x01, 0x3A, 0x4A, 0x20, 0x10, 0x10, 0x00};
static const uint8_t kCmdC6[]        = {0x05, 0x0A, 0x05, 0x0A, 0x00, 0xE0, 0x2E, 0x0B, 0x12, 0x22, 0x12, 0x22, 0x01, 0x03, 0x00, 0x3F, 0x6A, 0x18, 0xC8, 0x22};
static const uint8_t kCmdC7[]        = {0x50, 0x32, 0x28, 0x00, 0xA2, 0x80, 0x8F, 0x00, 0x80, 0xFF, 0x07, 0x11, 0x9C, 0x67, 0xFF, 0x24, 0x0C, 0x0D, 0x0E, 0x0F};
static const uint8_t kCmdC9[]        = {0x33, 0x44, 0x44, 0x01};
static const uint8_t kCmdCF[]        = {0x2C, 0x1E, 0x88, 0x58, 0x13, 0x18, 0x56, 0x18, 0x1E, 0x68, 0x88, 0x00, 0x65, 0x09, 0x22, 0xC4, 0x0C, 0x77, 0x22, 0x44, 0xAA, 0x55, 0x08, 0x08, 0x12, 0xA0, 0x08};
static const uint8_t kCmdD5[]        = {0x40, 0x8E, 0x8D, 0x01, 0x35, 0x04, 0x92, 0x74, 0x04, 0x92, 0x74, 0x04, 0x08, 0x6A, 0x04, 0x46, 0x03, 0x03, 0x03, 0x03, 0x82, 0x01, 0x03, 0x00, 0xE0, 0x51, 0xA1, 0x00, 0x00, 0x00};
static const uint8_t kCmdD6[]        = {0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE, 0x93, 0x00, 0x01, 0x83, 0x07, 0x07, 0x00, 0x07, 0x07, 0x00, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x00, 0x84, 0x00, 0x20, 0x01, 0x00};
static const uint8_t kCmdD7[]        = {0x03, 0x01, 0x0B, 0x09, 0x0F, 0x0D, 0x1E, 0x1F, 0x18, 0x1D, 0x1F, 0x19, 0x40, 0x8E, 0x04, 0x00, 0x20, 0xA0, 0x1F};
static const uint8_t kCmdD8[]        = {0x02, 0x00, 0x0A, 0x08, 0x0E, 0x0C, 0x1E, 0x1F, 0x18, 0x1D, 0x1F, 0x19};
static const uint8_t kCmdD9[]        = {0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F};
static const uint8_t kCmdDD[]        = {0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F};
static const uint8_t kCmdDF[]        = {0x44, 0x73, 0x4B, 0x69, 0x00, 0x0A, 0x02, 0x90};
static const uint8_t kCmdE0[]        = {0x3B, 0x28, 0x10, 0x16, 0x0C, 0x06, 0x11, 0x28, 0x5C, 0x21, 0x0D, 0x35, 0x13, 0x2C, 0x33, 0x28, 0x0D};
static const uint8_t kCmdE1[]        = {0x37, 0x28, 0x10, 0x16, 0x0B, 0x06, 0x11, 0x28, 0x5C, 0x21, 0x0D, 0x35, 0x14, 0x2C, 0x33, 0x28, 0x0F};
static const uint8_t kCmdE2[]        = {0x3B, 0x07, 0x12, 0x18, 0x0E, 0x0D, 0x17, 0x35, 0x44, 0x32, 0x0C, 0x14, 0x14, 0x36, 0x3A, 0x2F, 0x0D};
static const uint8_t kCmdE3[]        = {0x37, 0x07, 0x12, 0x18, 0x0E, 0x0D, 0x17, 0x35, 0x44, 0x32, 0x0C, 0x14, 0x14, 0x36, 0x32, 0x2F, 0x0F};
static const uint8_t kCmdE4[]        = {0x3B, 0x07, 0x12, 0x18, 0x0E, 0x0D, 0x17, 0x39, 0x44, 0x2E, 0x0C, 0x14, 0x14, 0x36, 0x3A, 0x2F, 0x0D};
static const uint8_t kCmdE5[]        = {0x37, 0x07, 0x12, 0x18, 0x0E, 0x0D, 0x17, 0x39, 0x44, 0x2E, 0x0C, 0x14, 0x14, 0x36, 0x3A, 0x2F, 0x0F};
static const uint8_t kCmdA4_1[]      = {0x85, 0x85, 0x95, 0x82, 0xAF, 0xAA, 0xAA, 0x80, 0x10, 0x30, 0x40, 0x40, 0x20, 0xFF, 0x60, 0x30};
static const uint8_t kCmdA4_2[]      = {0x85, 0x85, 0x95, 0x85};
static const uint8_t kCmdBB_Lock[]   = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t kCmd2C_Zero[]   = {0x00, 0x00, 0x00, 0x00};

static const axs15231b_lcd_init_cmd_t kJc3248InitCmds[] = {
    {0xBB, kCmdBB_Unlock, sizeof(kCmdBB_Unlock), 0},
    {0xA0, kCmdA0, sizeof(kCmdA0), 0},
    {0xA2, kCmdA2, sizeof(kCmdA2), 0},
    {0xD0, kCmdD0, sizeof(kCmdD0), 0},
    {0xA3, kCmdA3, sizeof(kCmdA3), 0},
    {0xC1, kCmdC1, sizeof(kCmdC1), 0},
    {0xC3, kCmdC3, sizeof(kCmdC3), 0},
    {0xC4, kCmdC4, sizeof(kCmdC4), 0},
    {0xC5, kCmdC5, sizeof(kCmdC5), 0},
    {0xC6, kCmdC6, sizeof(kCmdC6), 0},
    {0xC7, kCmdC7, sizeof(kCmdC7), 0},
    {0xC9, kCmdC9, sizeof(kCmdC9), 0},
    {0xCF, kCmdCF, sizeof(kCmdCF), 0},
    {0xD5, kCmdD5, sizeof(kCmdD5), 0},
    {0xD6, kCmdD6, sizeof(kCmdD6), 0},
    {0xD7, kCmdD7, sizeof(kCmdD7), 0},
    {0xD8, kCmdD8, sizeof(kCmdD8), 0},
    {0xD9, kCmdD9, sizeof(kCmdD9), 0},
    {0xDD, kCmdDD, sizeof(kCmdDD), 0},
    {0xDF, kCmdDF, sizeof(kCmdDF), 0},
    {0xE0, kCmdE0, sizeof(kCmdE0), 0},
    {0xE1, kCmdE1, sizeof(kCmdE1), 0},
    {0xE2, kCmdE2, sizeof(kCmdE2), 0},
    {0xE3, kCmdE3, sizeof(kCmdE3), 0},
    {0xE4, kCmdE4, sizeof(kCmdE4), 0},
    {0xE5, kCmdE5, sizeof(kCmdE5), 0},
    {0xA4, kCmdA4_1, sizeof(kCmdA4_1), 0},
    {0xA4, kCmdA4_2, sizeof(kCmdA4_2), 0},
    {0xBB, kCmdBB_Lock, sizeof(kCmdBB_Lock), 0},
    {0x13, nullptr, 0, 0},
    {0x11, nullptr, 0, 120},
    {0x2C, kCmd2C_Zero, sizeof(kCmd2C_Zero), 0},
};

static esp_lcd_panel_handle_t initDisplayPanel() {
    s_transDoneSem = xSemaphoreCreateBinary();
    assert(s_transDoneSem != nullptr);

    spi_bus_config_t busCfg = {};
    busCfg.data0_io_num = kLcdD0;
    busCfg.data1_io_num = kLcdD1;
    busCfg.sclk_io_num = kLcdPclk;
    busCfg.data2_io_num = kLcdD2;
    busCfg.data3_io_num = kLcdD3;
    busCfg.data4_io_num = -1;
    busCfg.data5_io_num = -1;
    busCfg.data6_io_num = -1;
    busCfg.data7_io_num = -1;
    busCfg.max_transfer_sz = kPanelW * kStripH * static_cast<int>(sizeof(uint16_t));
    busCfg.flags = SPICOMMON_BUSFLAG_MASTER | SPICOMMON_BUSFLAG_QUAD;
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &busCfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t ioHandle = nullptr;
    esp_lcd_panel_io_spi_config_t ioCfg = {};
    ioCfg.cs_gpio_num = kLcdCs;
    ioCfg.dc_gpio_num = -1;
    ioCfg.spi_mode = 3;
    ioCfg.pclk_hz = 40 * 1000 * 1000;
    ioCfg.trans_queue_depth = 10;
    ioCfg.on_color_trans_done = onColorTransDone;
    ioCfg.user_ctx = s_transDoneSem;
    ioCfg.lcd_cmd_bits = 32;
    ioCfg.lcd_param_bits = 8;
    ioCfg.flags.quad_mode = true;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(
        static_cast<esp_lcd_spi_bus_handle_t>(SPI2_HOST), &ioCfg, &ioHandle));

    axs15231b_vendor_config_t vendorCfg = {};
    vendorCfg.init_cmds = kJc3248InitCmds;
    vendorCfg.init_cmds_size = sizeof(kJc3248InitCmds) / sizeof(kJc3248InitCmds[0]);
    vendorCfg.flags.use_qspi_interface = 1;

    esp_lcd_panel_dev_config_t panelCfg = {};
    panelCfg.reset_gpio_num = GPIO_NUM_NC;
    panelCfg.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    panelCfg.bits_per_pixel = 16;
    panelCfg.vendor_config = &vendorCfg;

    esp_lcd_panel_handle_t panel = nullptr;
    ESP_ERROR_CHECK(esp_lcd_new_panel_axs15231b(ioHandle, &panelCfg, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
    // Upstream espressif/esp_lcd_axs15231b v2.1.1 wires base.disp_on_off to
    // panel_axs15231b_disp_off(panel, bool off), which sends DISPOFF (0x28) when
    // passed `true` and DISPON (0x29) when passed `false`! Guition's factory
    // firmware (0x4200f316) passes `false` (0) to send 0x29 Display ON.
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, false));

    initBacklight(CONFIG_YAD_BACKLIGHT_PCT);
    ESP_LOGI(TAG, "Display initialized (%dx%d QSPI, BL GPIO%d=%d%%)",
             kPanelW, kPanelH, static_cast<int>(kLcdBl), CONFIG_YAD_BACKLIGHT_PCT);
    return panel;
}

static esp_lcd_touch_handle_t initTouchPanel() {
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

    if (i2c_master_probe(i2cBus, ESP_LCD_TOUCH_IO_I2C_AXS15231B_ADDRESS, 100) != ESP_OK) {
        ESP_LOGW(TAG, "AXS15231B touch (0x%02X) did not ACK probe; touch disabled",
                 ESP_LCD_TOUCH_IO_I2C_AXS15231B_ADDRESS);
        return nullptr;
    }

    esp_lcd_panel_io_handle_t tpIo = nullptr;
    esp_lcd_panel_io_i2c_config_t tpIoCfg = {};
    tpIoCfg.dev_addr = ESP_LCD_TOUCH_IO_I2C_AXS15231B_ADDRESS;
    tpIoCfg.control_phase_bytes = 1;
    tpIoCfg.dc_bit_offset = 0;
    tpIoCfg.lcd_cmd_bits = 8;
    tpIoCfg.flags.disable_control_phase = 1;
    tpIoCfg.scl_speed_hz = 400000;
    if (esp_lcd_new_panel_io_i2c(i2cBus, &tpIoCfg, &tpIo) != ESP_OK) {
        ESP_LOGW(TAG, "Touch I2C IO init failed; touch disabled");
        return nullptr;
    }

    esp_lcd_touch_config_t tpCfg = {};
    tpCfg.x_max = kPanelW;
    tpCfg.y_max = kPanelH;
    tpCfg.rst_gpio_num = GPIO_NUM_NC;
    tpCfg.int_gpio_num = GPIO_NUM_NC;

    esp_lcd_touch_handle_t tp = nullptr;
    if (esp_lcd_touch_new_i2c_axs15231b(tpIo, &tpCfg, &tp) != ESP_OK) {
        ESP_LOGW(TAG, "AXS15231B touch init failed; continuing without touch");
        return nullptr;
    }
    return tp;
}

struct WifiNet {
    const char *ssid;
    const char *password;
};
static const WifiNet kWifiNets[] = {
    {CONFIG_YAD_WIFI_SSID, CONFIG_YAD_WIFI_PASSWORD},
    {CONFIG_YAD_WIFI_SSID2, CONFIG_YAD_WIFI_PASSWORD2},
};
static int wifiNetCount() { return (std::strlen(CONFIG_YAD_WIFI_SSID2) > 0) ? 2 : 1; }
static int s_wifiNet = 0;
static int s_wifiFails = 0;
constexpr int kWifiFailsBeforeSwitch = 3;

static void applyWifiNet(int idx) {
    const WifiNet &n = kWifiNets[idx];
    wifi_config_t wifiCfg = {};
    std::strncpy(reinterpret_cast<char *>(wifiCfg.sta.ssid), n.ssid, sizeof(wifiCfg.sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char *>(wifiCfg.sta.password), n.password, sizeof(wifiCfg.sta.password) - 1);
    wifiCfg.sta.threshold.authmode = (std::strlen(n.password) == 0) ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    // Several APs may broadcast the SSID. The default fast scan joins the first match it hears;
    // scan every channel and take the strongest instead (costs ~2 s per attempt).
    wifiCfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wifiCfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifiCfg));
}

static void wifiEventHandler(void * /*arg*/,
                             esp_event_base_t eventBase,
                             int32_t eventId,
                             void *eventData) {
    if (eventBase == WIFI_EVENT && eventId == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (eventBase == WIFI_EVENT && eventId == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifiHasIp = false;
        const auto *dc = static_cast<const wifi_event_sta_disconnected_t *>(eventData);
        ++s_wifiFails;
        ESP_LOGW(TAG, "Wi-Fi \"%s\" disconnected (reason %d, attempt %d); reconnecting...",
                 kWifiNets[s_wifiNet].ssid, dc ? static_cast<int>(dc->reason) : -1, s_wifiFails);
        if (wifiNetCount() > 1 && s_wifiFails >= kWifiFailsBeforeSwitch) {
            s_wifiNet = (s_wifiNet + 1) % wifiNetCount();
            s_wifiFails = 0;
            ESP_LOGW(TAG, "Wi-Fi: switching to \"%s\"", kWifiNets[s_wifiNet].ssid);
            applyWifiNet(s_wifiNet);
        }
        esp_wifi_connect();
    } else if (eventBase == IP_EVENT && eventId == IP_EVENT_STA_GOT_IP) {
        auto *ev = static_cast<ip_event_got_ip_t *>(eventData);
        s_wifiHasIp = true;
        s_wifiFails = 0;
        ESP_LOGI(TAG, "Wi-Fi IP: " IPSTR " on \"%s\"", IP2STR(&ev->ip_info.ip), kWifiNets[s_wifiNet].ssid);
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

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    applyWifiNet(0);
    ESP_ERROR_CHECK(esp_wifi_start());
    // USB-powered display: disable modem power-save so DNS/HTTP polls don't stall on DTIM beacons.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    if (std::strcmp(CONFIG_YAD_WIFI_SSID, "my-ssid") == 0 || std::strlen(CONFIG_YAD_WIFI_SSID) == 0) {
        ESP_LOGW(TAG, "Wi-Fi SSID is not configured; set it in `idf.py menuconfig` -> YAD JC3248W535C Configuration");
    }
}

static inline uint16_t formatRgb565(uint16_t px) {
#if CONFIG_YAD_SWAP_RGB565
    return static_cast<uint16_t>((px >> 8) | (px << 8));
#else
    return px;
#endif
}

// AXS15231B in QSPI mode omits RASET and expects full-width sequential strips from y=0..480.
// Single-threaded strip pipeline: rasterizes strip N+1 in internal SRAM while QSPI DMA sends strip N,
// and pumps engine.step() periodically so sockets stay responsive.
static void flushPreparedFrame(esp_lcd_panel_handle_t panel,
                               yad::YadEngine &engine,
                               uint16_t *dmaStripBuf) {
#if CONFIG_YAD_ORIENTATION_LANDSCAPE
    const yad::Framebuffer &fb = engine.renderStrip(0, engine.height());
    engine.step();
    const uint16_t *src = fb.data565();
    if (!src) return;
    const int fbW = fb.width();
    const int fbH = fb.height();
    bool dmaInFlight = false;
    int stripIdx = 0;
    for (int y0 = 0; y0 < kPanelH; y0 += kStripH, ++stripIdx) {
        const int h = std::min(kStripH, kPanelH - y0);
        if (dmaInFlight) {
            xSemaphoreTake(s_transDoneSem, portMAX_DELAY);
            dmaInFlight = false;
        }
        for (int dy = 0; dy < h; ++dy) {
            const int py = y0 + dy;
            uint16_t *dstRow = dmaStripBuf + dy * kPanelW;
            const int srcX = py;
            for (int px = 0; px < kPanelW; ++px) {
                const int srcY = (fbH - 1) - px;
                dstRow[px] = formatRgb565(src[srcY * fbW + srcX]);
            }
        }
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, y0, kPanelW, y0 + h, dmaStripBuf));
        dmaInFlight = true;
        if ((stripIdx & 3) == 3) engine.step();
    }
    if (dmaInFlight) {
        xSemaphoreTake(s_transDoneSem, portMAX_DELAY);
    }
#else
    const int stepH = std::max(1, engine.stripHeight());
    if (stepH >= engine.height()) {
        const yad::Framebuffer &fb = engine.renderStrip(0, engine.height());
        engine.step();
        const uint16_t *src = fb.data565();
        if (!src) return;
        for (int y0 = 0; y0 < kPanelH; y0 += kStripH) {
            const int h = std::min(kStripH, kPanelH - y0);
            const int count = kPanelW * h;
            const uint16_t *stripSrc = src + y0 * kPanelW;
            for (int i = 0; i < count; ++i) {
                dmaStripBuf[i] = formatRgb565(stripSrc[i]);
            }
            ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, y0, kPanelW, y0 + h, dmaStripBuf));
            xSemaphoreTake(s_transDoneSem, portMAX_DELAY);
        }
        return;
    }

    bool dmaInFlight = false;
    int stripIdx = 0;
    for (int y0 = 0; y0 < kPanelH; y0 += kStripH, ++stripIdx) {
        const int h = std::min(kStripH, kPanelH - y0);
        // Render next strip into yad's SRAM buffer while SPI2 DMA is still sending the previous dmaStripBuf!
        const yad::Framebuffer &strip = engine.renderStrip(y0, h);
        const int rows = strip.stripHeight();
        const int count = kPanelW * rows;
        const uint16_t *stripSrc = strip.data565();

        if (dmaInFlight) {
            xSemaphoreTake(s_transDoneSem, portMAX_DELAY);
            dmaInFlight = false;
        }
        for (int i = 0; i < count; ++i) {
            dmaStripBuf[i] = formatRgb565(stripSrc[i]);
        }
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, y0, kPanelW, y0 + rows, dmaStripBuf));
        dmaInFlight = true;
        if ((stripIdx & 3) == 3) engine.step();
    }
    if (dmaInFlight) {
        xSemaphoreTake(s_transDoneSem, portMAX_DELAY);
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

}  // namespace

extern "C" void app_main(void) {
    static yad::Esp32Platform platform;
    if (std::strlen(CONFIG_YAD_HA_TOKEN) > 0) {
        platform.setToken(CONFIG_YAD_HA_TOKEN);
    }

#if CONFIG_YAD_ORIENTATION_LANDSCAPE
    constexpr int kRenderW = 480;
    constexpr int kRenderH = 320;
#else
    constexpr int kRenderW = 320;
    constexpr int kRenderH = 480;
#endif

    static yad::YadEngine engine(platform, kRenderW, kRenderH, yad::PixelFormat::RGB565, kEngineStripH);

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

    auto *dmaStripBuf = static_cast<uint16_t *>(
        heap_caps_malloc(kPanelW * kStripH * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    assert(dmaStripBuf != nullptr);

    // Clear GRAM to black once before enabling touch so no power-on snow flashes
    // and the AXS15231B TDDI scan is active before probing I2C 0x3B.
    std::fill_n(dmaStripBuf, kPanelW * kStripH, uint16_t{0});
    for (int y0 = 0; y0 < kPanelH; y0 += kStripH) {
        const int h = std::min(kStripH, kPanelH - y0);
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, y0, kPanelW, y0 + h, dmaStripBuf));
        xSemaphoreTake(s_transDoneSem, portMAX_DELAY);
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
    uint32_t frameCount = 0;
    int touchErrStreak = 0;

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
#if CONFIG_YAD_ORIENTATION_LANDSCAPE
                    const int rx = static_cast<int>(pt.y);
                    const int ry = (kRenderH - 1) - static_cast<int>(pt.x);
#else
                    const int rx = static_cast<int>(pt.x);
                    const int ry = static_cast<int>(pt.y);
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
            flushPreparedFrame(panel, engine, dmaStripBuf);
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
                static uint64_t lastPhotoLogMs = 0;
                if (const auto pd = engine.photoDiagnostics();
                    pd.enabled && pd.activeOnPage && frameNowMs - lastPhotoLogMs >= 10000) {
                    lastPhotoLogMs = frameNowMs;
                    ESP_LOGI(TAG, "[photo] ok=%llu fail=%llu %dx%d->%dx%d %uB fetch=%u decode=%u ms psram_free=%u%s%s",
                             static_cast<unsigned long long>(pd.okCount),
                             static_cast<unsigned long long>(pd.failCount), pd.srcW, pd.srcH, pd.outW, pd.outH,
                             static_cast<unsigned>(pd.lastBytes), static_cast<unsigned>(pd.lastFetchMs),
                             static_cast<unsigned>(pd.lastDecodeMs),
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                             pd.lastError.empty() ? "" : " err=", pd.lastError.c_str());
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS((s_wifiHasIp && engine.hasActiveWork()) ? 1 : 10));
    }
}
