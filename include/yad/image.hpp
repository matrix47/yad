#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace yad {

// Decoded RGB565 image (native-endian uint16_t per pixel, row-major, tightly packed).
struct Image565 {
    int width = 0;
    int height = 0;
    std::vector<uint16_t> px;

    bool empty() const { return width <= 0 || height <= 0 || px.empty(); }
    void clear() {
        width = height = 0;
        std::vector<uint16_t>().swap(px);
    }
};

// Reads width/height from the SOFn marker. sofMarker receives 0xC0..0xCF (0 when not found).
bool jpegDimensions(const uint8_t *data, size_t len, int &width, int &height, int *sofMarker = nullptr);

// Losslessly rewrites a sequential Huffman JPEG (SOF0/SOF1, 8-bit, one interleaved scan) as a
// strict baseline file: Huffman codes are re-emitted with the standard Annex K tables (2 DC + 2 AC),
// pixel data is untouched. Lets baseline-only decoders open files from encoders that use extra
// tables. APPn/COM segments are dropped. Returns false (with err) for unsupported inputs.
bool jpegToBaseline(const uint8_t *data, size_t len, std::vector<uint8_t> &out, std::string *err = nullptr);

// True if the file is already strict baseline as baseline-only decoders expect it: SOF0, Huffman
// table ids 0/1 only, first component on DC0/AC0 and the others on DC1/AC1.
bool jpegIsStrictBaseline(const uint8_t *data, size_t len);

// Largest size with the source aspect ratio that fits inside boxW x boxH, rounded down to `multiple`.
void fitContain(int srcW, int srcH, int boxW, int boxH, int multiple, int &outW, int &outH);

// Bilinear resample of a packed RGB888 image into dst (dstW x dstH RGB565).
void resampleRgb888To565(const uint8_t *src, int srcW, int srcH, int srcStride, Image565 &dst, int dstW, int dstH);

}  // namespace yad
