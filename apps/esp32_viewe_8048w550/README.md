# YAD Firmware for VIEWE 5.0" 800x480 (`UEDX80480050E-WB-A` / `WB-B`)

Standalone ESP-IDF (>= 5.2) firmware running `yad` on the **VIEWE 5.0" 800×480 Smart Display** (`ESP32-S3-MCN16R8`, 16-bit Parallel RGB565 `ST7262` panel + `GT911` capacitive touch, 16 MB Flash, 8 MB Octal PSRAM).

## Configure & Build

1. Source ESP-IDF:
   ```bash
   source ~/esp/esp-idf/export.sh
   ```
2. Edit `main/dashboard.json` (git-ignored; copy from `main/dashboard.example.json` on a fresh clone) with your `node_exporter` / Home Assistant URLs and entities.
3. Configure Wi-Fi, Home Assistant token, hostname (`esp2` default), timezone, and orientation:
   ```bash
   cd apps/esp32_viewe_8048w550
   idf.py set-target esp32s3
   idf.py menuconfig
   ```
   Open **YAD Viewe 5.0" 800x480 Configuration** to set your Wi-Fi SSID/password, optional `HA_TOKEN` and Immich API key (for the photo frame, [extras/immich](../../extras/immich/README.md)), hostname, NTP server, POSIX timezone, and orientation (`800x480` landscape default, `480x800` portrait, or `180°` flip).
4. Build and flash over the `UART` Type-C port (`/dev/ttyUSB0` — note `GPIO19/20` native USB pins are wired to `GT911` touch I2C on this board):
   ```bash
   idf.py build
   idf.py -p /dev/ttyUSB0 flash monitor
   ```

## Notes
- **Preview layout on Linux first:**
  ```bash
  ./build/yad_preview -s 800x480 -f rgb565 -c apps/esp32_viewe_8048w550/main/dashboard.json
  ```
- **GT911 Touch Auto-Detection:** Probes both `0x5D` and `0x14` on `I2C0` (`SDA=GPIO19`, `SCL=GPIO20`), supporting both `WB-A` and `WB-B` PCB revisions automatically.
- **PSRAM XIP & Bounce Buffers:** `sdkconfig.defaults` enables `CONFIG_SPIRAM_FETCH_INSTRUCTIONS=y`, `CONFIG_SPIRAM_RODATA=y`, `CONFIG_LCD_RGB_RESTART_IN_VSYNC=y`, and `800×10` internal SRAM bounce buffers to prevent RGB scanline drift during Wi-Fi/flash activity.
