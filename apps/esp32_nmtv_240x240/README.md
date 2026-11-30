# YAD Firmware for NM-TV-154 (`1.54"` `240x240` ESP32 Cube)

Standalone ESP-IDF (>= 5.2) firmware running `yad` on the **NMMiner NM-TV-154 / SmallTV ESP32** (`ESP32-WROOM-32`, 4 MB Flash, **no PSRAM**, `1.54"` `240×240` `ST7789` SPI IPS + top capacitive touch pad on `GPIO 32`).

Uses `libyad`'s **scanline / strip renderer** (`CONFIG_YAD_STRIP_LINES=8` by default = `3.8 KB` internal SRAM; set to `1` for pure `480 B` single-line rendering) so Wi-Fi, `node_exporter` polling, and Home Assistant TLS 1.3 WebSocket all fit comfortably in internal SRAM without PSRAM.

Without PSRAM the engine scrapes `node_exporter` **without gzip**: the gzip path needs a 32 KB window, ~9 KB of tables and a buffer per compressed body, which does not fit next to Wi-Fi and the Home Assistant TLS session. Plain-text scrapes (~50-60 KB each) stream through the parser unbuffered.

## Pinout (`NM-TV-154`)
- **SPI2/HSPI (`ST7789` `240×240`, 40 MHz):** `SCLK=GPIO14`, `MOSI=GPIO13`, `CS=GPIO15`, `DC=GPIO2`, no `RST` line (software reset). Read from the factory NMMiner firmware's `NMTV154` board class.
- **Power & Backlight:** `LCD_PWR=GPIO21` (active-low), `BL=GPIO19` (LEDC PWM, active-low default)
- **Top Touch Button (`T9`):** `GPIO32` — **tap** = next page, **long-press (0.65s)** = previous page

## Backup Factory Firmware First
```bash
source ~/esp/esp-idf/export.sh
esptool.py --chip esp32 -p /dev/ttyUSB0 -b 921600 flash_id
# Adjust 0x400000 (4 MB) if flash_id reports 8 MB (0x800000) or 16 MB (0x1000000):
esptool.py --chip esp32 -p /dev/ttyUSB0 -b 921600 read_flash 0x0 0x400000 ~/nmtv_240x240_factory.bin
```

## Configure, Build & Flash
1. Copy `main/dashboard.example.json` to `main/dashboard.json` (git-ignored) and adjust your `node_exporter` / Home Assistant endpoints.
2. Build and flash:
   ```bash
   cd apps/esp32_nmtv_240x240
   idf.py set-target esp32
   idf.py menuconfig   # set Wi-Fi + HA_TOKEN under "YAD NM-TV 1.54\" 240x240 Configuration"
   idf.py -p /dev/ttyUSB0 build flash monitor
   ```

## Preview on Linux (1-line or 8-line strip mode)
```bash
./build/yad_preview -s 240x240 -f rgb565 --strip-lines 1 --no-local -c apps/esp32_nmtv_240x240/main/dashboard.json
```
