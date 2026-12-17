#pragma once

#include "yad/text_buf.hpp"
#include "yad_immich/image.hpp"
#include <cstddef>
#include <cstdint>

namespace yad::immich {

// Decodes JPEGs to RGB565 in memory reserved once by prepare(), so decoding a photo allocates
// nothing: the transcoder's tables, and on ESP-IDF the esp_new_jpeg decoder's working memory
// (served from a reserved arena, see jpeg_memory_esp.cpp).
class JpegDecoder {
public:
    JpegDecoder() = default;
    ~JpegDecoder();
    JpegDecoder(const JpegDecoder &) = delete;
    JpegDecoder &operator=(const JpegDecoder &) = delete;

    // Reserves the working memory for output images up to maxWidth pixels wide; false when there
    // is not enough memory.
    bool prepare(int maxWidth);

    // Decodes a JPEG scaled to exactly outW x outH (callers keep the aspect ratio and pass
    // multiples of 8) into `out`, whose storage must hold it. `data` holds `len` bytes in a buffer
    // of `capacity` bytes (>= len) that the decoder uses as scratch: its content is lost. Returns
    // false with `err` set when unsupported or on failure.
    bool decode(uint8_t *data, size_t len, size_t capacity, int outW, int outH, Image565 &out, TextBuf<64> &err);

    // Decoder allocations the reserved memory could not serve (they went to the heap instead).
    static unsigned spills();

private:
    void *tables_ = nullptr;  // jpegTranscodeTablesBytes()
};

#if defined(ESP_PLATFORM)
// The arena esp_new_jpeg allocates from (jpeg_memory_esp.cpp), in PSRAM when there is any.
// Reserved once, never freed.
bool jpegArenaReserve(size_t bytes);
unsigned jpegArenaSpills();
#endif

}  // namespace yad::immich
