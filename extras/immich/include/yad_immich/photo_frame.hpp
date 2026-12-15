#pragma once

// The Immich photo frame: a full-screen app beside the yad dashboard. It shows a random photo
// from an Immich server, fitted with black bars, and changes it every interval_ms; a tap asks to go
// back to the dashboard. Nothing in yad's core depends on it: a device links it and registers it
// as an app (see yad::esp32app::Board::apps).

#include "yad/platform.hpp"
#include "yad/screen.hpp"

#include <memory>
#include <string_view>

namespace yad::immich {

// settingsJson: the device's dashboard settings as JSON; the frame reads its "immich" object:
//   "immich": { "url": "http://host:2283", "api_key": "...", "interval_ms": 10000,
//               "album_ids": [], "favorites_only": false, "orientation": "landscape" }
// The API key may also come from api_key_env (default IMMICH_API_KEY) or api_key_file. stripLines
// is the render strip height (0 = full framebuffer), as for the dashboard.
std::unique_ptr<IScreenApp> createPhotoFrame(IPlatform &platform, int width, int height, int stripLines,
                                             std::string_view settingsJson);

}  // namespace yad::immich
