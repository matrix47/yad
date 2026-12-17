# Immich photo frame

A full-screen app beside the yad dashboard (see "Apps beside the dashboard" in the main README).
It shows a random photo from an [Immich](https://immich.app) server, fitted with black bars, and
changes it every `interval_ms`. The next photo is downloaded and decoded in the background. Any tap
goes back to the dashboard. Nothing is fetched while the dashboard shows.

The device creates the frame at startup, and the frame reserves all its memory then (in PSRAM on
the ESP32 boards): a 2 MB download buffer, two screen-sized RGB565 images, and the JPEG decoder's
working memory (screen width x 192 bytes + 24 KB). It draws into the dashboard's framebuffer,
which is idle while the frame is on screen. Showing photos, and switching to the frame and back,
allocates nothing. Search replies are read in place (`json_view.hpp`).

yad's core does not depend on it. The JC3248W535C and Viewe boards link it as the IDF component
`immich` and register it as `app:photos`; on the desktop it builds as `libyad_immich`
(`YAD_BUILD_IMMICH`, on by default), which no desktop app links.

## Config

The frame reads the `immich` object (and the theme's `muted` colour and `font_size` for its status
text) from the device's `dashboard.json`. Reach it with a tap action, e.g. a page switcher tab:

```json
"immich": {
  "url": "http://192.168.1.10:2283",
  "interval_ms": 10000,
  "album_ids": [],
  "favorites_only": false,
  "orientation": "landscape"
},
"pages": [
  { "name": "main",
    "rows": [ …,
      { "height": 24, "columns": [
        { "width": "1*", "card_type": "page_switcher", "card_params": { "links": "photos=app:photos" } } ] } ] }
]
```

- `orientation`: `landscape` (wide) or `portrait` (tall) shows only photos of that shape; omit it
  for any. Each search fetches a batch of random candidates and filters them by size.
- API key permissions: `asset.read` (random search) and `asset.view` (preview download). The key
  comes from `api_key`, `api_key_env` (default `IMMICH_API_KEY`) or `api_key_file`. On the ESP32
  boards, set it in menuconfig (`YAD_IMMICH_API_KEY`, exposed as `IMMICH_API_KEY`) and leave
  `api_key` out of `dashboard.json`, the same way the Home Assistant token stays out of it.
- `size`: the Immich thumbnail size to download (default `preview`); `tls_verify` (default true).

## Decoding

`esp_new_jpeg` on the ESP32 boards, libjpeg-turbo on Linux (picked up via pkg-config; without it
photos fail with a status message). Immich previews are often SOF1 JPEGs with a third Huffman
table, which the baseline-only ESP32 decoder rejects, so those are re-encoded losslessly to
standard baseline tables first (`jpegToBaselineInPlace`; same pixels, ~6% larger), inside the
download buffer so no second multi-MB block is needed. That needs room behind the file: previews up
to ~1.3 MB always fit the 2 MB buffer (Immich's 1440p previews are 0.1-1 MB).

`esp_new_jpeg` is a prebuilt library that allocates its working memory per decode (preferring
internal RAM). The link redirects those calls (`--wrap`) to an arena reserved once in PSRAM
(`src/jpeg_memory_esp.cpp`); anything it cannot hold goes to the heap as before and shows as
`spills=` in the frame's log line.
