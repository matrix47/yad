# TODO

## Viewe 5" (esp2): internal SRAM too fragmented for the JPEG decoder's work buffer

While the photo frame (extras/immich) decodes a 640x480 photo, esp_new_jpeg asks for a 60 KB
16-byte-aligned buffer in internal RAM (`alloc failed: 61440 B caps=0x804 in
heap_caps_aligned_alloc`). The largest free internal block is 31,744 B from the moment Home
Assistant connects, so it never fits and the decoder falls back to PSRAM: decodes take 1-2.3 s,
against 0.4-1.3 s on the JC3248W535C (esp1, 320 wide, no failures). Every photo still decodes.

Not new: the old firmware (d4988b0) had the same 31,744 B largest block. Suspending the dashboard
for the photo frame frees 17-38 KB of internal SRAM in total but not a contiguous 60 KB.

To find out: what splits internal RAM at boot (RGB panel driver / bounce buffers, Wi-Fi, the HA
TLS session?). Log `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)` after each init step
in `apps/esp32_viewe_8048w550/main/app_main.cpp` and `esp32app::run`. Fixes could be allocating
something big earlier or from PSRAM, or reserving a 60 KB block before Wi-Fi/TLS that the photo
frame releases just before decoding.
