#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <vector>

namespace yad::immich {

// 16-byte-aligned storage, so SIMD JPEG decoders can write straight into an Image565.
template <class T>
struct Aligned16Allocator {
    using value_type = T;
    Aligned16Allocator() = default;
    template <class U>
    Aligned16Allocator(const Aligned16Allocator<U> &) {}
    T *allocate(size_t n) { return static_cast<T *>(::operator new(n * sizeof(T), std::align_val_t{16})); }
    void deallocate(T *p, size_t) { ::operator delete(p, std::align_val_t{16}); }
    template <class U>
    bool operator==(const Aligned16Allocator<U> &) const { return true; }
    template <class U>
    bool operator!=(const Aligned16Allocator<U> &) const { return false; }
};

// Decoded RGB565 image (native-endian uint16_t per pixel, row-major, tightly packed).
struct Image565 {
    int width = 0;
    int height = 0;
    std::vector<uint16_t, Aligned16Allocator<uint16_t>> px;

    bool empty() const { return width <= 0 || height <= 0 || px.empty(); }
    void clear() {
        width = height = 0;
        decltype(px)().swap(px);
    }
};

// Reads width/height from the SOFn marker. sofMarker receives 0xC0..0xCF (0 when not found).
bool jpegDimensions(const uint8_t *data, size_t len, int &width, int &height, int *sofMarker = nullptr);

// Losslessly rewrites a sequential Huffman JPEG (SOF0/SOF1, 8-bit, one interleaved scan) as a
// strict baseline file: Huffman codes are re-emitted with the standard Annex K tables (2 DC + 2 AC),
// pixel data is untouched. Lets baseline-only decoders open files from encoders that use extra
// tables. APPn/COM segments are dropped. Returns false (with err) for unsupported inputs.
// Default output capacity jpegToBaseline reserves for a `len`-byte input. It never grows the output
// past its reserve (fails with "transcoded output too large" instead); callers may retry larger.
inline size_t jpegBaselineReserve(size_t len) { return len + len / 8 + 32 * 1024; }
bool jpegToBaseline(const uint8_t *data, size_t len, std::vector<uint8_t> &out, std::string *err = nullptr,
                    size_t reserveBytes = 0);

// Buffer size that lets jpegToBaselineInPlace handle a `len`-byte JPEG: re-encoding with the
// standard tables usually stays near the input size but can grow it noticeably.
inline size_t jpegInPlaceCapacity(size_t len) { return len + len / 2 + 64 * 1024; }

// Same transcode without a second buffer: `buf` holds `len` JPEG bytes and has `cap` bytes of room
// (cap >= len + 64 KB). The input is moved to the tail and the baseline JPEG written from the head,
// never past what has been read. On success the result is buf[0, outLen). The input is destroyed
// either way.
bool jpegToBaselineInPlace(uint8_t *buf, size_t len, size_t cap, size_t &outLen, std::string *err = nullptr);

// True if the file is already strict baseline as baseline-only decoders expect it: SOF0, Huffman
// table ids 0/1 only, first component on DC0/AC0 and the others on DC1/AC1.
bool jpegIsStrictBaseline(const uint8_t *data, size_t len);

// Largest size with the source aspect ratio that fits inside boxW x boxH, rounded down to `multiple`.
void fitContain(int srcW, int srcH, int boxW, int boxH, int multiple, int &outW, int &outH);

// Bilinear resample of a packed RGB888 image into dst (dstW x dstH RGB565).
void resampleRgb888To565(const uint8_t *src, int srcW, int srcH, int srcStride, Image565 &dst, int dstW, int dstH);

}  // namespace yad::immich
