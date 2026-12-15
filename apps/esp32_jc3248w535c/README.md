# YAD Firmware for Guition JC3248W535C (ESP32-S3)

Standalone ESP-IDF (>= 5.2) firmware running `yad` directly on the **Guition JC3248W535C** (`320×480` IPS, `AXS15231B` QSPI display + I2C capacitive touch, 16 MB Flash, 8 MB Octal PSRAM).

## Configure & Build

1. Source ESP-IDF:
   ```bash
   source ~/esp/esp-idf/export.sh
   ```
2. Edit [main/dashboard.json](main/dashboard.json) with your `node_exporter` / Home Assistant URLs and entities.
3. Configure Wi-Fi, Home Assistant token, timezone, and orientation:
   ```bash
   cd apps/esp32_jc3248w535c
   idf.py set-target esp32s3
   idf.py menuconfig
   ```
   Open **YAD JC3248W535C Configuration** to set your Wi-Fi SSID/password, optional `HA_TOKEN` and Immich API key (for the photo frame, [extras/immich](../../extras/immich/README.md)), NTP server, POSIX timezone, and orientation (`320x480` portrait default or `480x320` landscape).
4. Build and flash over USB-C:
   ```bash
   idf.py build
   idf.py -p /dev/ttyACM0 flash monitor
   ```

## Notes
- **Touch page switching:** Tap any page tab in the bottom `page_switcher` row to jump straight to that page (pages without a `page_switcher` card fall back to left/right-half tap cycling).
- **Preview layout on Linux first:**
  ```bash
  ./build/yad_preview -s 320x480 -f rgb565 -c apps/esp32_jc3248w535c/main/dashboard.json
  ```
- **Colors / Rotation:** If colors look inverted/swapped or landscape is upside down for your stand, toggle `CONFIG_YAD_SWAP_RGB565` in `menuconfig` or flip the rotation mapping in `flushFramebuffer()` inside `main/app_main.cpp`.
- **`esp_lcd_axs15231b` `disp_on_off` quirk:** Upstream `espressif/esp_lcd_axs15231b` (v2.1.1) wires `base.disp_on_off` to `panel_axs15231b_disp_off(panel, bool off)`, which sends `0x28` (`DISPOFF`) on `true` and `0x29` (`DISPON`) on `false`. Keep `esp_lcd_panel_disp_on_off(panel, false)` in `main/app_main.cpp` unless upstream fixes that polarity, and initialize I2C touch (`0x3B` on `SDA=4, SCL=8`, polled with `int_gpio_num = -1`) after the LCD panel is active.
