#pragma once

#include <cstddef>
#include <cstdint>

namespace yad::immich {

// Decoded RGB565 image (native-endian uint16_t per pixel, row-major, tightly packed) in storage
// reserved once and 16-byte aligned, so SIMD JPEG decoders can write straight into it. Holding a
// smaller image later reuses the same storage.
class Image565 {
public:
    Image565() = default;
    ~Image565();
    Image565(const Image565 &) = delete;
    Image565 &operator=(const Image565 &) = delete;

    // Room for `pixels` pixels; false (and nothing reserved) when there is no such block.
    bool reserve(size_t pixels);
    void release();
    size_t capacity() const { return cap_; }
    // Sets the size of the image held; false when it does not fit the reserved storage.
    bool setSize(int w, int h);
    void clear() { width = height = 0; }
    bool empty() const { return width <= 0 || height <= 0; }
    uint16_t *data() { return px_; }
    const uint16_t *data() const { return px_; }
    friend void swap(Image565 &a, Image565 &b) noexcept;

    int width = 0;
    int height = 0;

private:
    uint16_t *px_ = nullptr;
    size_t cap_ = 0;
};

// Reads width/height from the SOFn marker. sofMarker receives 0xC0..0xCF (0 when not found).
bool jpegDimensions(const uint8_t *data, size_t len, int &width, int &height, int *sofMarker = nullptr);

// Losslessly rewrites a sequential Huffman JPEG (SOF0/SOF1, 8-bit, one interleaved scan) as a
// strict baseline file: Huffman codes are re-emitted with the standard Annex K tables (2 DC + 2 AC),
// pixel data is untouched. Lets baseline-only decoders open files from encoders that use extra
// tables. APPn/COM segments are dropped.
//
// It runs in place: `buf` holds `len` JPEG bytes and has `cap` bytes of room (cap >= len + 64 KB;
// jpegInPlaceCapacity(len) is enough for any file, as re-encoding with the standard tables can grow
// it noticeably). The input is moved to the tail and the baseline JPEG written from the head, never
// past what has been read. On success the result is buf[0, outLen). The input is destroyed either
// way. `tables` is the transcoder's working memory, jpegTranscodeTablesBytes() bytes aligned to 8,
// reserved by the caller. On failure `err` names the reason (a string literal).
inline size_t jpegInPlaceCapacity(size_t len) { return len + len / 2 + 64 * 1024; }
size_t jpegTranscodeTablesBytes();
bool jpegToBaselineInPlace(uint8_t *buf, size_t len, size_t cap, void *tables, size_t &outLen, const char *&err);

// True if the file is already strict baseline as baseline-only decoders expect it: SOF0, Huffman
// table ids 0/1 only, first component on DC0/AC0 and the others on DC1/AC1.
bool jpegIsStrictBaseline(const uint8_t *data, size_t len);

// Largest size with the source aspect ratio that fits inside boxW x boxH, rounded down to `multiple`.
void fitContain(int srcW, int srcH, int boxW, int boxH, int multiple, int &outW, int &outH);

// Bilinear resample of a packed RGB888 image into dst (dstW x dstH RGB565); false when dst's
// storage is too small.
bool resampleRgb888To565(const uint8_t *src, int srcW, int srcH, int srcStride, Image565 &dst, int dstW, int dstH);

}  // namespace yad::immich
