#include "yad_immich/image.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <new>
#include <utility>

namespace yad::immich {

Image565::~Image565() { release(); }

void Image565::release() {
    if (px_) ::operator delete(px_, std::align_val_t{16});
    px_ = nullptr;
    cap_ = 0;
    width = height = 0;
}

bool Image565::reserve(size_t pixels) {
    if (pixels <= cap_) return true;
    if (pixels > SIZE_MAX / sizeof(uint16_t)) return false;
    void *p = ::operator new(pixels * sizeof(uint16_t), std::align_val_t{16}, std::nothrow);
    if (!p) return false;
    if (px_) ::operator delete(px_, std::align_val_t{16});
    px_ = static_cast<uint16_t *>(p);
    cap_ = pixels;
    width = height = 0;
    return true;
}

bool Image565::setSize(int w, int h) {
    if (w <= 0 || h <= 0 || static_cast<size_t>(w) * static_cast<size_t>(h) > cap_) return false;
    width = w;
    height = h;
    return true;
}

void swap(Image565 &a, Image565 &b) noexcept {
    std::swap(a.width, b.width);
    std::swap(a.height, b.height);
    std::swap(a.px_, b.px_);
    std::swap(a.cap_, b.cap_);
}

bool jpegDimensions(const uint8_t *data, size_t len, int &width, int &height, int *sofMarker) {
    width = height = 0;
    if (sofMarker) *sofMarker = 0;
    if (!data || len < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
    size_t i = 2;
    while (i + 4 <= len) {
        if (data[i] != 0xFF) return false;
        const uint8_t m = data[i + 1];
        if (m == 0xFF) {  // fill byte
            ++i;
            continue;
        }
        i += 2;
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) continue;
        if (m == 0xD9 || m == 0xDA) return false;  // EOI / SOS before any SOF
        if (i + 2 > len) return false;
        const size_t segLen = (static_cast<size_t>(data[i]) << 8) | data[i + 1];
        if (segLen < 2 || i + segLen > len) return false;
        // SOF0..SOF15 except DHT (C4), JPG (C8), DAC (CC)
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            if (segLen < 7) return false;
            height = (data[i + 3] << 8) | data[i + 4];
            width = (data[i + 5] << 8) | data[i + 6];
            if (sofMarker) *sofMarker = m;
            return width > 0 && height > 0;
        }
        i += segLen;
    }
    return false;
}

void fitContain(int srcW, int srcH, int boxW, int boxH, int multiple, int &outW, int &outH) {
    outW = outH = 0;
    if (srcW <= 0 || srcH <= 0 || boxW <= 0 || boxH <= 0) return;
    if (multiple < 1) multiple = 1;
    // Compare srcW/srcH against boxW/boxH without floating point.
    long long w, h;
    if (static_cast<long long>(srcW) * boxH >= static_cast<long long>(boxW) * srcH) {
        w = boxW;
        h = static_cast<long long>(srcH) * boxW / srcW;
    } else {
        h = boxH;
        w = static_cast<long long>(srcW) * boxH / srcH;
    }
    w -= w % multiple;
    h -= h % multiple;
    outW = static_cast<int>(std::max<long long>(multiple, w));
    outH = static_cast<int>(std::max<long long>(multiple, h));
}

bool resampleRgb888To565(const uint8_t *src, int srcW, int srcH, int srcStride, Image565 &dst, int dstW, int dstH) {
    if (!src || srcW <= 0 || srcH <= 0 || !dst.setSize(dstW, dstH)) return false;

    // 16.16 fixed point, sampling at pixel centres.
    const int64_t sx = (static_cast<int64_t>(srcW) << 16) / dstW;
    const int64_t sy = (static_cast<int64_t>(srcH) << 16) / dstH;
    for (int y = 0; y < dstH; ++y) {
        int64_t fy = (y * sy) + (sy >> 1) - (1 << 15);
        if (fy < 0) fy = 0;
        int y0 = static_cast<int>(fy >> 16);
        if (y0 > srcH - 1) y0 = srcH - 1;
        const int y1 = std::min(y0 + 1, srcH - 1);
        const int wy = static_cast<int>((fy >> 8) & 0xFF);
        const uint8_t *r0 = src + static_cast<size_t>(y0) * srcStride;
        const uint8_t *r1 = src + static_cast<size_t>(y1) * srcStride;
        uint16_t *out = dst.data() + static_cast<size_t>(y) * dstW;
        for (int x = 0; x < dstW; ++x) {
            int64_t fx = (x * sx) + (sx >> 1) - (1 << 15);
            if (fx < 0) fx = 0;
            int x0 = static_cast<int>(fx >> 16);
            if (x0 > srcW - 1) x0 = srcW - 1;
            const int x1 = std::min(x0 + 1, srcW - 1);
            const int wx = static_cast<int>((fx >> 8) & 0xFF);
            int c[3];
            for (int k = 0; k < 3; ++k) {
                const int a = r0[x0 * 3 + k], b = r0[x1 * 3 + k];
                const int cc = r1[x0 * 3 + k], d = r1[x1 * 3 + k];
                const int top = a * 256 + (b - a) * wx;
                const int bot = cc * 256 + (d - cc) * wx;
                c[k] = (top * 256 + (bot - top) * wy) >> 16;
            }
            out[x] = static_cast<uint16_t>(((c[0] & 0xF8) << 8) | ((c[1] & 0xFC) << 3) | (c[2] >> 3));
        }
    }
    return true;
}

}  // namespace yad::immich

// ---------------------------------------------------------------------------------------------
// Huffman re-encoding to strict baseline
// ---------------------------------------------------------------------------------------------
namespace yad::immich {
namespace {

// ITU T.81 Annex K.3 standard tables.
const uint8_t kStdDcLumBits[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
const uint8_t kStdDcLumVals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
const uint8_t kStdDcChrBits[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
const uint8_t kStdDcChrVals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
const uint8_t kStdAcLumBits[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
const uint8_t kStdAcLumVals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa};
const uint8_t kStdAcChrBits[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
const uint8_t kStdAcChrVals[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa};

struct DecTable {
    bool valid = false;
    int32_t maxcode[18];
    int32_t valptr[17];
    int32_t mincode[17];
    uint8_t vals[256];
    // 9-bit lookahead: (len << 8) | symbol, 0 = slow path
    uint16_t look[512];

    bool build(const uint8_t bits[16], const uint8_t *v, int nv) {
        int total = 0;
        for (int i = 0; i < 16; ++i) total += bits[i];
        if (total > 256 || total != nv) return false;
        std::copy(v, v + nv, vals);
        std::fill(look, look + 512, 0);
        int code = 0, k = 0;
        for (int l = 1; l <= 16; ++l) {
            valptr[l] = k;
            mincode[l] = code;
            for (int i = 0; i < bits[l - 1]; ++i, ++k, ++code) {
                if (l <= 9) {
                    const int shift = 9 - l;
                    for (int f = 0; f < (1 << shift); ++f) look[(code << shift) | f] = static_cast<uint16_t>((l << 8) | vals[k]);
                }
            }
            maxcode[l] = bits[l - 1] ? code - 1 : -1;
            if (code > (1 << l)) return false;
            code <<= 1;
        }
        maxcode[17] = 0x7FFFFFFF;
        valid = true;
        return true;
    }
};

struct EncTable {
    uint16_t code[256];
    uint8_t size[256];
    void build(const uint8_t bits[16], const uint8_t *v) {
        std::fill(size, size + 256, 0);
        int c = 0, k = 0;
        for (int l = 1; l <= 16; ++l) {
            for (int i = 0; i < bits[l - 1]; ++i, ++k, ++c) {
                code[v[k]] = static_cast<uint16_t>(c);
                size[v[k]] = static_cast<uint8_t>(l);
            }
            c <<= 1;
        }
    }
};

class BitReader {
public:
    BitReader(const uint8_t *d, size_t n) : d_(d), n_(n) {}
    size_t pos() const { return p_; }
    bool hitMarker() const { return marker_ != 0; }
    uint8_t marker() const { return marker_; }

    // Ensures at least `need` bits are buffered (zeros are fed after a marker / end of data).
    void fill(int need) {
        while (cnt_ < need) {
            uint32_t byte = 0;
            if (!marker_ && p_ < n_) {
                byte = d_[p_];
                if (byte == 0xFF) {
                    const uint8_t nx = (p_ + 1 < n_) ? d_[p_ + 1] : 0xD9;
                    if (nx == 0x00) {
                        p_ += 2;
                    } else {
                        marker_ = nx;  // leave p_ on the marker
                        byte = 0;
                        ++overrun_;
                    }
                } else {
                    ++p_;
                }
            } else {
                ++overrun_;
            }
            acc_ |= byte << (24 - cnt_);
            cnt_ += 8;
        }
    }
    uint32_t peek(int n) {
        fill(n);
        return acc_ >> (32 - n);
    }
    void skip(int n) {
        acc_ <<= n;
        cnt_ -= n;
    }
    uint32_t get(int n) {
        if (n == 0) return 0;
        const uint32_t v = peek(n);
        skip(n);
        return v;
    }
    int decode(const DecTable &t) {
        const uint32_t pk = peek(9);
        const uint16_t e = t.look[pk];
        if (e) {
            skip(e >> 8);
            return e & 0xFF;
        }
        int32_t code = static_cast<int32_t>(get(9));
        int l = 9;
        while (l < 16 && code > t.maxcode[l]) {
            code = (code << 1) | static_cast<int32_t>(get(1));
            ++l;
        }
        if (code > t.maxcode[l]) return -1;
        return t.vals[t.valptr[l] + code - t.mincode[l]];
    }
    // Discard buffered bits and consume an RSTn marker. Returns false if it isn't there.
    bool restart() {
        acc_ = 0;
        cnt_ = 0;
        overrun_ = 0;
        if (!marker_) {
            // Skip fill bytes up to the marker.
            while (p_ < n_ && d_[p_] != 0xFF) ++p_;
            while (p_ + 1 < n_ && d_[p_] == 0xFF && d_[p_ + 1] == 0xFF) ++p_;
            if (p_ + 1 >= n_) return false;
            marker_ = d_[p_ + 1];
        }
        if (marker_ < 0xD0 || marker_ > 0xD7) return false;
        p_ += 2;
        marker_ = 0;
        return true;
    }
    int overrun() const { return overrun_; }

private:
    const uint8_t *d_;
    size_t n_;
    size_t p_ = 0;
    uint32_t acc_ = 0;
    int cnt_ = 0;
    uint8_t marker_ = 0;
    int overrun_ = 0;
};

// Bounded output: never writes past `limit` (sets `overflow` instead). In-place transcoding moves
// `limit` up behind the reader so output only overwrites input that was already consumed.
struct SpanOut {
    uint8_t *base = nullptr;
    size_t pos = 0;
    size_t limit = 0;
    bool overflow = false;
    void push_back(uint8_t b) {
        if (pos < limit) base[pos++] = b;
        else overflow = true;
    }
};

// A few bytes built on the stack (segment payloads, the kept DQT segments).
template <size_t N>
struct FixedOut {
    uint8_t b[N];
    size_t pos = 0;
    bool overflow = false;
    void push_back(uint8_t x) {
        if (pos < N) b[pos++] = x;
        else overflow = true;
    }
    const uint8_t *data() const { return b; }
    size_t size() const { return pos; }
};

template <class O>
void appendBytes(O &o, const uint8_t *p, size_t n) {
    for (size_t k = 0; k < n; ++k) o.push_back(p[k]);
}

class BitWriter {
public:
    explicit BitWriter(SpanOut &o) : o_(o) {}
    void put(uint32_t bits, int n) {
        if (n == 0) return;
        acc_ = (acc_ << n) | (bits & ((1u << n) - 1));
        cnt_ += n;
        while (cnt_ >= 8) {
            const uint8_t b = static_cast<uint8_t>(acc_ >> (cnt_ - 8));
            o_.push_back(b);
            if (b == 0xFF) o_.push_back(0x00);
            cnt_ -= 8;
        }
    }
    void flush() {
        if (cnt_ > 0) put((1u << (8 - cnt_)) - 1, 8 - cnt_);
        acc_ = 0;
    }

private:
    SpanOut &o_;
    uint32_t acc_ = 0;
    int cnt_ = 0;
};

template <class O>
void putSeg(O &o, uint8_t marker, const uint8_t *payload, size_t n) {
    o.push_back(0xFF);
    o.push_back(marker);
    o.push_back(static_cast<uint8_t>((n + 2) >> 8));
    o.push_back(static_cast<uint8_t>((n + 2) & 0xFF));
    appendBytes(o, payload, n);
}

template <class O>
void putDht(O &o, uint8_t tcth, const uint8_t bits[16], const uint8_t *vals) {
    int n = 0;
    for (int i = 0; i < 16; ++i) n += bits[i];
    FixedOut<1 + 16 + 256> p;
    p.push_back(tcth);
    appendBytes(p, bits, 16);
    appendBytes(p, vals, static_cast<size_t>(n));
    putSeg(o, 0xC4, p.data(), p.size());
}

struct Comp {
    uint8_t id = 0, h = 1, v = 1, tq = 0;
    int dcSel = 0, acSel = 0;
};

}  // namespace

bool jpegIsStrictBaseline(const uint8_t *data, size_t len) {
    if (!data || len < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
    size_t i = 2;
    bool sof0 = false;
    while (i + 4 <= len) {
        if (data[i] != 0xFF) return false;
        const uint8_t m = data[i + 1];
        if (m == 0xFF) { ++i; continue; }
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
        if (m == 0xD9) return false;
        const size_t L = (static_cast<size_t>(data[i + 2]) << 8) | data[i + 3];
        if (L < 2 || i + 2 + L > len) return false;
        const uint8_t *s = data + i + 4;
        const size_t n = L - 2;
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            if (m != 0xC0) return false;
            sof0 = true;
        } else if (m == 0xC4) {
            size_t j = 0;
            while (j + 17 <= n) {
                if ((s[j] & 0x0F) > 1) return false;
                int cnt = 0;
                for (int k = 1; k <= 16; ++k) cnt += s[j + k];
                j += 17 + cnt;
            }
        } else if (m == 0xDA) {
            // Baseline-only decoders (esp_new_jpeg) also assume the canonical table assignment:
            // first component DC0/AC0, the others DC1/AC1. Anything else gets re-encoded.
            if (!sof0 || n < 1) return false;
            const int ns = s[0];
            if (n < static_cast<size_t>(1 + 2 * ns)) return false;
            for (int k = 0; k < ns; ++k) {
                if (s[2 + 2 * k] != (k == 0 ? 0x00 : 0x11)) return false;
            }
            return true;
        }
        i += 2 + L;
    }
    return false;
}

namespace {

// ~15 KB of tables: kept off the (small, on MCUs) task stack, in memory the caller reserved.
struct TranscodeTables {
    DecTable dc[4], ac[4];
    EncTable encDc[2], encAc[2];
};

// Re-encodes `data` as strict baseline into `out`, in place: the input lives inside out.base at
// `srcOffset` and out.limit trails the reader.
bool transcodeToBaseline(const uint8_t *data, size_t len, SpanOut &out, size_t srcOffset, TranscodeTables &tabs,
                         const char *&err) {
    auto fail = [&](const char *why) {
        err = why;
        return false;
    };
    if (!data || len < 4 || data[0] != 0xFF || data[1] != 0xD8) return fail("not a JPEG");

    DecTable *dc = tabs.dc;
    DecTable *ac = tabs.ac;
    for (int k = 0; k < 4; ++k) dc[k].valid = ac[k].valid = false;
    FixedOut<1024> dqt;  // the DQT segments, copied as they are (4 tables take 4 x 133 bytes at most)
    Comp comps[4];
    int compCount = 0;
    int width = 0, height = 0;
    unsigned restartInterval = 0;
    bool haveSof = false;
    size_t i = 2;
    size_t scanStart = 0;
    Comp scanComps[4];
    int scanCount = 0;

    while (i + 4 <= len) {
        if (data[i] != 0xFF) return fail("bad marker");
        const uint8_t m = data[i + 1];
        if (m == 0xFF) { ++i; continue; }
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
        if (m == 0xD9) return fail("no scan");
        const size_t L = (static_cast<size_t>(data[i + 2]) << 8) | data[i + 3];
        if (L < 2 || i + 2 + L > len) return fail("truncated segment");
        const uint8_t *s = data + i + 4;
        const size_t n = L - 2;

        if (m == 0xDB) {
            putSeg(dqt, 0xDB, s, n);
            if (dqt.overflow) return fail("too many quantization tables");
        } else if (m == 0xC4) {
            size_t j = 0;
            while (j + 17 <= n) {
                const int tc = s[j] >> 4, th = s[j] & 0x0F;
                int cnt = 0;
                for (int k = 1; k <= 16; ++k) cnt += s[j + k];
                if (tc > 1 || th > 3 || j + 17 + cnt > n) return fail("bad DHT");
                DecTable &t = tc ? ac[th] : dc[th];
                if (!t.build(s + j + 1, s + j + 17, cnt)) return fail("bad DHT");
                j += 17 + cnt;
            }
        } else if (m == 0xDD) {
            if (n < 2) return fail("bad DRI");
            restartInterval = (s[0] << 8) | s[1];
        } else if (m == 0xC0 || m == 0xC1) {
            if (n < 6 || s[0] != 8) return fail("unsupported precision");
            height = (s[1] << 8) | s[2];
            width = (s[3] << 8) | s[4];
            const int nf = s[5];
            if (nf < 1 || nf > 4 || n < static_cast<size_t>(6 + 3 * nf)) return fail("bad SOF");
            compCount = 0;
            for (int k = 0; k < nf; ++k) {
                Comp c;
                c.id = s[6 + 3 * k];
                c.h = s[7 + 3 * k] >> 4;
                c.v = s[7 + 3 * k] & 0x0F;
                c.tq = s[8 + 3 * k];
                if (c.h < 1 || c.h > 4 || c.v < 1 || c.v > 4) return fail("bad sampling");
                comps[compCount++] = c;
            }
            haveSof = true;
        } else if (m >= 0xC2 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            return fail("progressive/arithmetic JPEG not supported");
        } else if (m == 0xDA) {
            if (!haveSof || width <= 0 || height <= 0) return fail("SOS before SOF");
            const int ns = s[0];
            if (ns != compCount || n < static_cast<size_t>(1 + 2 * ns + 3)) {
                return fail("multi-scan JPEG not supported");
            }
            for (int k = 0; k < ns; ++k) {
                const uint8_t cid = s[1 + 2 * k];
                const Comp *it = std::find_if(comps, comps + compCount, [&](const Comp &c) { return c.id == cid; });
                if (it == comps + compCount) return fail("bad SOS component");
                Comp c = *it;
                c.dcSel = s[2 + 2 * k] >> 4;
                c.acSel = s[2 + 2 * k] & 0x0F;
                if (c.dcSel > 3 || c.acSel > 3 || !dc[c.dcSel].valid || !ac[c.acSel].valid) return fail("missing Huffman table");
                scanComps[scanCount++] = c;
            }
            const uint8_t ss = s[1 + 2 * ns], se = s[2 + 2 * ns], ahal = s[3 + 2 * ns];
            if (ss != 0 || se != 63 || ahal != 0) return fail("not a sequential scan");
            scanStart = i + 2 + L;
            break;
        }
        // APPn, COM and anything else: dropped.
        i += 2 + L;
    }
    if (scanStart == 0) return fail("no scan");

    // Output header.
    out.push_back(0xFF);
    out.push_back(0xD8);
    appendBytes(out, dqt.data(), dqt.size());
    {
        FixedOut<6 + 3 * 4> p;
        p.push_back(8);
        p.push_back(static_cast<uint8_t>(height >> 8));
        p.push_back(static_cast<uint8_t>(height & 0xFF));
        p.push_back(static_cast<uint8_t>(width >> 8));
        p.push_back(static_cast<uint8_t>(width & 0xFF));
        p.push_back(static_cast<uint8_t>(compCount));
        for (int k = 0; k < compCount; ++k) {
            const Comp &c = comps[k];
            p.push_back(c.id);
            p.push_back(static_cast<uint8_t>((c.h << 4) | c.v));
            p.push_back(c.tq);
        }
        putSeg(out, 0xC0, p.data(), p.size());
    }
    putDht(out, 0x00, kStdDcLumBits, kStdDcLumVals);
    putDht(out, 0x10, kStdAcLumBits, kStdAcLumVals);
    const bool color = scanCount > 1;
    if (color) {
        putDht(out, 0x01, kStdDcChrBits, kStdDcChrVals);
        putDht(out, 0x11, kStdAcChrBits, kStdAcChrVals);
    }
    if (restartInterval) {
        const uint8_t p[2] = {static_cast<uint8_t>(restartInterval >> 8), static_cast<uint8_t>(restartInterval & 0xFF)};
        putSeg(out, 0xDD, p, 2);
    }
    {
        FixedOut<1 + 2 * 4 + 3> p;
        p.push_back(static_cast<uint8_t>(scanCount));
        for (int k = 0; k < scanCount; ++k) {
            p.push_back(scanComps[k].id);
            p.push_back(k == 0 ? 0x00 : 0x11);
        }
        p.push_back(0);
        p.push_back(63);
        p.push_back(0);
        putSeg(out, 0xDA, p.data(), p.size());
    }

    EncTable *encDc = tabs.encDc;
    EncTable *encAc = tabs.encAc;
    encDc[0].build(kStdDcLumBits, kStdDcLumVals);
    encAc[0].build(kStdAcLumBits, kStdAcLumVals);
    encDc[1].build(kStdDcChrBits, kStdDcChrVals);
    encAc[1].build(kStdAcChrBits, kStdAcChrVals);

    // MCU geometry.
    int hmax = 1, vmax = 1;
    for (int k = 0; k < compCount; ++k) {
        const Comp &c = comps[k];
        hmax = std::max<int>(hmax, c.h);
        vmax = std::max<int>(vmax, c.v);
    }
    long mcus;
    int blocksPer[4] = {};  // blocks per MCU, per scan component
    if (scanCount == 1) {
        // Non-interleaved: one block per MCU, sized by the component's own resolution.
        const Comp &c = scanComps[0];
        const int cw = (width * c.h + hmax - 1) / hmax;
        const int ch = (height * c.v + vmax - 1) / vmax;
        mcus = static_cast<long>((cw + 7) / 8) * ((ch + 7) / 8);
        blocksPer[0] = 1;
    } else {
        const int mcuW = 8 * hmax, mcuH = 8 * vmax;
        mcus = static_cast<long>((width + mcuW - 1) / mcuW) * ((height + mcuH - 1) / mcuH);
        for (int k = 0; k < scanCount; ++k) blocksPer[k] = scanComps[k].h * scanComps[k].v;
    }

    BitReader br(data + scanStart, len - scanStart);
    BitWriter bw(out);
    int rstIdx = 0;
    for (long mcu = 0; mcu < mcus; ++mcu) {
        // In place, output may only reach input the reader has already consumed. Keep a margin:
        // one MCU (<= 10 blocks, byte-stuffed) writes far less than this.
        out.limit = srcOffset + scanStart + br.pos();
        if (out.overflow || out.pos + 8 * 1024 > out.limit) return fail("transcoded output too large");
        if (restartInterval && mcu > 0 && (mcu % restartInterval) == 0) {
            if (!br.restart()) return fail("missing restart marker");
            bw.flush();
            out.push_back(0xFF);
            out.push_back(static_cast<uint8_t>(0xD0 + rstIdx));
            rstIdx = (rstIdx + 1) & 7;
        }
        for (int k = 0; k < scanCount; ++k) {
            const DecTable &dTab = dc[scanComps[k].dcSel];
            const DecTable &aTab = ac[scanComps[k].acSel];
            const EncTable &eDc = encDc[k == 0 ? 0 : 1];
            const EncTable &eAc = encAc[k == 0 ? 0 : 1];
            for (int b = 0; b < blocksPer[k]; ++b) {
                const int t = br.decode(dTab);
                if (t < 0 || t > 11 || !eDc.size[t]) return fail("bad DC code");
                bw.put(eDc.code[t], eDc.size[t]);
                bw.put(br.get(t), t);
                for (int kk = 1; kk < 64;) {
                    const int rs = br.decode(aTab);
                    if (rs < 0 || !eAc.size[rs]) return fail("bad AC code");
                    bw.put(eAc.code[rs], eAc.size[rs]);
                    const int r = rs >> 4, sz = rs & 0x0F;
                    if (sz == 0) {
                        if (r == 15) {
                            kk += 16;
                            continue;
                        }
                        break;  // EOB
                    }
                    kk += r;
                    bw.put(br.get(sz), sz);
                    ++kk;
                }
                if (br.overrun() > 4) return fail("truncated scan data");
            }
        }
    }
    bw.flush();
    out.push_back(0xFF);
    out.push_back(0xD9);
    if (out.overflow) return fail("transcoded output too large");
    err = "";
    return true;
}

}  // namespace

size_t jpegTranscodeTablesBytes() { return sizeof(TranscodeTables); }

bool jpegToBaselineInPlace(uint8_t *buf, size_t len, size_t cap, void *tables, size_t &outLen, const char *&err) {
    outLen = 0;
    if (!buf || !tables || cap < len + 64 * 1024) {
        err = "no room to transcode in place";
        return false;
    }
    // Input to the tail, output from the head: the header goes into the gap, scan data trails the reader.
    const size_t srcOffset = cap - len;
    std::memmove(buf + srcOffset, buf, len);
    SpanOut so;
    so.base = buf;
    so.limit = srcOffset;
    if (!transcodeToBaseline(buf + srcOffset, len, so, srcOffset, *static_cast<TranscodeTables *>(tables), err)) {
        return false;
    }
    outLen = so.pos;
    return true;
}

}  // namespace yad::immich
