// JPEG decoding for the photo frame: esp_new_jpeg on the ESP32 boards, libturbojpeg on Linux.
#include "jpeg_decode.hpp"

#if defined(ESP_PLATFORM)
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#elif defined(YAD_HAVE_TURBOJPEG)
#include <turbojpeg.h>
#endif

#include <algorithm>
#include <string>
#include <vector>

namespace yad::immich {

#if defined(ESP_PLATFORM)

static bool espDecodeOnce(uint8_t *data, size_t len, int outW, int outH, Image565 &out, std::string &err) {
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
        err = "header rc=" + std::to_string(static_cast<int>(rc));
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
        // Check each block before allocating it, since a failed allocation aborts.
        const size_t outBytes = static_cast<size_t>(outW) * outH * sizeof(uint16_t);
        if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < static_cast<size_t>(outLen) + 64 * 1024) {
            err = "no memory for decoded image";
        } else {
            std::vector<uint8_t, Aligned16Allocator<uint8_t>> rgb(static_cast<size_t>(outLen));
            io.outbuf = rgb.data();
            rc = jpeg_dec_process(dec, &io);
            jpeg_dec_close(dec);
            dec = nullptr;
            if (rc == JPEG_ERR_OK) {
                if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < outBytes + 64 * 1024) {
                    err = "no memory for resampled image";
                } else {
                    resampleRgb888To565(rgb.data(), midW, midH, midW * 3, out, outW, outH);
                    ok = true;
                }
            }
        }
    } else if (rc == JPEG_ERR_OK && !twoStep && outLen == outW * outH * 2) {
        // Decode straight into the (16-byte-aligned) image instead of a decoder buffer plus a copy:
        // the copy needed a second ~700 KB block, which fragmented PSRAM often could not supply.
        // Check first, since a failed allocation aborts.
        if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < static_cast<size_t>(outLen) + 64 * 1024) {
            err = "no memory for decoded image";
        } else {
            out.px.resize(static_cast<size_t>(outW) * outH);
            io.outbuf = reinterpret_cast<uint8_t *>(out.px.data());
            rc = jpeg_dec_process(dec, &io);
            if (rc == JPEG_ERR_OK) {
                out.width = outW;
                out.height = outH;
                ok = true;
            } else {
                out.clear();
            }
        }
    } else if (rc == JPEG_ERR_OK) {
        err = "unexpected out size " + std::to_string(outLen);
    }
    if (!ok && err.empty()) err = "rc=" + std::to_string(static_cast<int>(rc));
    if (dec) jpeg_dec_close(dec);
    return ok;
}

bool decodeJpeg(uint8_t *data, size_t len, size_t capacity, int outW, int outH, Image565 &out, std::string &err) {
    // esp_new_jpeg is strictly baseline (SOF0, 2 DC + 2 AC Huffman tables). Encoders such as Immich's
    // emit SOF1 with a third table, so re-encode those losslessly to standard tables first.
    if (jpegIsStrictBaseline(data, len)) return espDecodeOnce(data, len, outW, outH, out, err);

    // Preferred: transcode inside the download buffer, so no second multi-MB block is needed
    // (separate buffers fragmented PSRAM until large previews no longer fit).
    std::string terr;
    if (capacity >= len + 64 * 1024) {
        size_t outLen = 0;
        if (!jpegToBaselineInPlace(data, len, capacity, outLen, &terr)) {
            err = "transcode: " + terr;
            return false;
        }
        return espDecodeOnce(data, outLen, outW, outH, out, err);
    }

    // Fallback: a temporary buffer, only if the heap has a block for it (a failed operator new
    // aborts). Retry once larger, since re-encoding can grow small, highly compressed files a lot.
    const size_t reserves[] = {jpegInPlaceCapacity(len), len * 2 + 64 * 1024};
    for (size_t reserve : reserves) {
        const size_t need = reserve + 64 * 1024;
        const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        if (largest < need) {
            err = "no memory to transcode (need " + std::to_string(need / 1024) + " KB, largest " +
                  std::to_string(largest / 1024) + " KB)";
            return false;
        }
        std::vector<uint8_t> baseline;
        if (jpegToBaseline(data, len, baseline, &terr, reserve)) {
            return espDecodeOnce(baseline.data(), baseline.size(), outW, outH, out, err);
        }
        if (terr != "transcoded output too large") break;
    }
    err = "transcode: " + terr;
    return false;
}

#elif defined(YAD_HAVE_TURBOJPEG)

bool decodeJpeg(uint8_t *data, size_t len, size_t capacity, int outW, int outH, Image565 &out, std::string &err) {
    (void)capacity;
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
        std::vector<uint8_t> rgb(static_cast<size_t>(bestW) * bestH * 3);
        if (tj3Decompress8(tj, data, len, rgb.data(), bestW * 3, TJPF_RGB) == 0) {
            resampleRgb888To565(rgb.data(), bestW, bestH, bestW * 3, out, outW, outH);
            ok = true;
        }
    }
    if (!ok) err = tj3GetErrorStr(tj);
    tj3Destroy(tj);
    return ok;
}

#else

bool decodeJpeg(uint8_t *data, size_t len, size_t capacity, int outW, int outH, Image565 &out, std::string &err) {
    (void)data; (void)len; (void)capacity; (void)outW; (void)outH; (void)out;
    err = "no JPEG decoder in this build (libturbojpeg not found)";
    return false;
}

#endif

}  // namespace yad::immich
