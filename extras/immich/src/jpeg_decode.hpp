#pragma once

#include "yad_immich/image.hpp"
#include <cstddef>
#include <cstdint>
#include <string>

namespace yad::immich {

// Decodes a JPEG scaled to exactly outW x outH (callers keep the aspect ratio and pass multiples
// of 8). Returns false with `err` set when unsupported or on failure. `data` holds `len` bytes in a
// buffer of `capacity` bytes (>= len) that the decoder may use as scratch; its content is lost.
bool decodeJpeg(uint8_t *data, size_t len, size_t capacity, int outW, int outH, Image565 &out, std::string &err);

}  // namespace yad::immich
