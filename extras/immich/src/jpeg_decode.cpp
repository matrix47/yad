// JPEG decoding for the photo frame: esp_new_jpeg on the ESP32 boards, libturbojpeg on Linux.
#include "jpeg_decode.hpp"

#if defined(ESP_PLATFORM)
#include "esp_jpeg_dec.h"
#elif defined(YAD_HAVE_TURBOJPEG)
#include <turbojpeg.h>
#endif

#include <algorithm>
#include <new>

namespace yad::immich {

namespace {

// The part of `buf` after its first `used` bytes, 16-byte aligned: room for an intermediate image.
uint8_t *spareAfter(uint8_t *buf, size_t used, size_t capacity, size_t &spareLen) {
    const uintptr_t at = (reinterpret_cast<uintptr_t>(buf) + used + 15) & ~static_cast<uintptr_t>(15);
    const uintptr_t end = reinterpret_cast<uintptr_t>(buf) + capacity;
    spareLen = at < end ? end - at : 0;
    return reinterpret_cast<uint8_t *>(at);
}

}  // namespace

JpegDecoder::~JpegDecoder() { ::operator delete(tables_); }

#if defined(ESP_PLATFORM)

namespace {

// esp_new_jpeg 1.0.2, measured: an image W pixels wide takes W x 96 bytes of row buffers (twice
// that for some scale factors, e.g. 972 -> 632 wide) and up to ~20 KB of tables per decoder
// instance.
constexpr size_t kRowBytesPerPixel = 192;
constexpr size_t kTablesBytes = 24 * 1024;

bool espDecodeOnce(uint8_t *data, size_t len, size_t capacity, int outW, int outH, Image565 &out,
                   TextBuf<64> &err) {
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    jpeg_dec_handle_t dec = nullptr;
    jpeg_dec_io_t io = {};
    io.inbuf = data;
    io.inbuf_len = static_cast<int>(len);
    jpeg_dec_header_info_t info = {};

    // Header first, to know whether scaling is needed at all.
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) {
        err = "jpeg_dec_open";
        return false;
    }
    jpeg_error_t rc = jpeg_dec_parse_header(dec, &io, &info);
    jpeg_dec_close(dec);
    dec = nullptr;
    if (rc != JPEG_ERR_OK) {
        err.format("header rc=%d", static_cast<int>(rc));
        return false;
    }

    // The decoder scales down by at most 1/8 (to multiples of 8). Wider panoramas than that
    // decode at the smallest size it allows, as RGB888, and are resampled to outW x outH here.
    const auto minScaled = [](int src) { return ((src + 7) / 8 + 7) / 8 * 8; };
    const int midW = std::max(outW, minScaled(info.width));
    const int midH = std::max(outH, minScaled(info.height));
    const bool twoStep = midW != outW || midH != outH;
    if (info.width != midW || info.height != midH) {
        cfg.scale.width = static_cast<uint16_t>(midW);
        cfg.scale.height = static_cast<uint16_t>(midH);
    }
    if (twoStep) cfg.output_type = JPEG_PIXEL_FORMAT_RGB888;

    io = {};
    io.inbuf = data;
    io.inbuf_len = static_cast<int>(len);
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) {
        err = "jpeg_dec_open(scale)";
        return false;
    }
    bool ok = false;
    int outLen = 0;
    rc = jpeg_dec_parse_header(dec, &io, &info);
    if (rc == JPEG_ERR_OK) rc = jpeg_dec_get_outbuf_len(dec, &outLen);
    if (rc == JPEG_ERR_OK && twoStep && outLen == midW * midH * 3) {
        // The intermediate image goes behind the JPEG in its own buffer.
        size_t spareLen = 0;
        uint8_t *rgb = spareAfter(data, len, capacity, spareLen);
        if (spareLen < static_cast<size_t>(outLen)) {
            err = "photo too large to scale";
        } else {
            io.outbuf = rgb;
            rc = jpeg_dec_process(dec, &io);
            jpeg_dec_close(dec);
            dec = nullptr;
            if (rc == JPEG_ERR_OK) {
                ok = resampleRgb888To565(rgb, midW, midH, midW * 3, out, outW, outH);
                if (!ok) err = "image buffer too small";
            }
        }
    } else if (rc == JPEG_ERR_OK && !twoStep && outLen == outW * outH * 2) {
        // Decode straight into the (16-byte-aligned) image instead of a decoder buffer plus a copy.
        if (!out.setSize(outW, outH)) {
            err = "image buffer too small";
        } else {
            io.outbuf = reinterpret_cast<uint8_t *>(out.data());
            rc = jpeg_dec_process(dec, &io);
            ok = rc == JPEG_ERR_OK;
            if (!ok) out.clear();
        }
    } else if (rc == JPEG_ERR_OK) {
        err.format("unexpected out size %d", outLen);
    }
    if (!ok && err.empty()) err.format("rc=%d", static_cast<int>(rc));
    if (dec) jpeg_dec_close(dec);
    return ok;
}

}  // namespace

bool JpegDecoder::prepare(int maxWidth) {
    if (!tables_) tables_ = ::operator new(jpegTranscodeTablesBytes(), std::nothrow);
    if (!tables_) return false;
    const size_t rows = static_cast<size_t>(std::max(0, maxWidth)) * kRowBytesPerPixel;
    return jpegArenaReserve(rows + kTablesBytes);
}

bool JpegDecoder::decode(uint8_t *data, size_t len, size_t capacity, int outW, int outH, Image565 &out,
                         TextBuf<64> &err) {
    err.clear();
    // esp_new_jpeg is strictly baseline (SOF0, 2 DC + 2 AC Huffman tables). Encoders such as Immich's
    // emit SOF1 with a third table, so re-encode those losslessly to standard tables first, inside
    // the download buffer.
    if (jpegIsStrictBaseline(data, len)) return espDecodeOnce(data, len, capacity, outW, outH, out, err);
    size_t baselineLen = 0;
    const char *why = "";
    if (!jpegToBaselineInPlace(data, len, capacity, tables_, baselineLen, why)) {
        err.format("transcode: %s", why);
        return false;
    }
    return espDecodeOnce(data, baselineLen, capacity, outW, outH, out, err);
}

unsigned JpegDecoder::spills() { return jpegArenaSpills(); }

#elif defined(YAD_HAVE_TURBOJPEG)

bool JpegDecoder::prepare(int) { return true; }

bool JpegDecoder::decode(uint8_t *data, size_t len, size_t capacity, int outW, int outH, Image565 &out,
                         TextBuf<64> &err) {
    err.clear();
    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    if (!tj) {
        err = "tj3Init failed";
        return false;
    }
    bool ok = false;
    if (tj3DecompressHeader(tj, data, len) == 0) {
        const int w = tj3Get(tj, TJPARAM_JPEGWIDTH);
        const int h = tj3Get(tj, TJPARAM_JPEGHEIGHT);
        // Smallest libjpeg DCT scaling factor that still covers the target, then bilinear.
        int nsf = 0;
        const tjscalingfactor *sfs = tj3GetScalingFactors(&nsf);
        tjscalingfactor best = {1, 1};
        int bestW = w, bestH = h;
        for (int i = 0; i < nsf; ++i) {
            const int sw = TJSCALED(w, sfs[i]);
            const int sh = TJSCALED(h, sfs[i]);
            if (sw >= outW && sh >= outH && sw * sh < bestW * bestH) {
                best = sfs[i];
                bestW = sw;
                bestH = sh;
            }
        }
        tj3SetScalingFactor(tj, best);
        // Put the intermediate image behind the JPEG in its own buffer when it fits; fall back to
        // a temporary heap buffer on desktop if a large preview + scaled RGB888 exceeds capacity.
        const size_t rgbBytes = static_cast<size_t>(bestW) * static_cast<size_t>(bestH) * 3;
        size_t spareLen = 0;
        uint8_t *rgb = spareAfter(data, len, capacity, spareLen);
        uint8_t *ownedRgb = nullptr;
        if (spareLen < rgbBytes) {
            ownedRgb = new (std::nothrow) uint8_t[rgbBytes];
            rgb = ownedRgb;
        }
        if (!rgb) {
            err = "no memory to scale";
        } else if (tj3Decompress8(tj, data, len, rgb, bestW * 3, TJPF_RGB) == 0) {
            ok = resampleRgb888To565(rgb, bestW, bestH, bestW * 3, out, outW, outH);
            if (!ok) err = "image buffer too small";
        } else {
            err = tj3GetErrorStr(tj);
        }
        delete[] ownedRgb;
    } else {
        err = tj3GetErrorStr(tj);
    }
    tj3Destroy(tj);
    return ok;
}

unsigned JpegDecoder::spills() { return 0; }

#else

bool JpegDecoder::prepare(int) { return true; }

bool JpegDecoder::decode(uint8_t *, size_t, size_t, int, int, Image565 &, TextBuf<64> &err) {
    err = "no JPEG decoder in this build (libturbojpeg not found)";
    return false;
}

unsigned JpegDecoder::spills() { return 0; }

#endif

}  // namespace yad::immich
