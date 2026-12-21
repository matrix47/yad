#include "yad/fb.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace yad {

static inline uint16_t pack565(uint8_t r, uint8_t g, uint8_t b) {
    return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline uint32_t pack32(uint8_t r, uint8_t g, uint8_t b) {
    return 0xFF000000u | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
}

static inline uint16_t blend565(uint16_t dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return dst;
    if (a == 255) return pack565(r, g, b);

    const uint8_t dr = static_cast<uint8_t>(((dst >> 11) & 0x1F) * 255 / 31);
    const uint8_t dg = static_cast<uint8_t>(((dst >> 5) & 0x3F) * 255 / 63);
    const uint8_t db = static_cast<uint8_t>((dst & 0x1F) * 255 / 31);

    const uint16_t inv = 255u - a;
    const uint8_t or_ = static_cast<uint8_t>((r * a + dr * inv) / 255u);
    const uint8_t og_ = static_cast<uint8_t>((g * a + dg * inv) / 255u);
    const uint8_t ob_ = static_cast<uint8_t>((b * a + db * inv) / 255u);
    return pack565(or_, og_, ob_);
}

static inline uint32_t blend32(uint32_t dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return dst;
    if (a == 255) return pack32(r, g, b);

    const uint8_t dr = static_cast<uint8_t>((dst >> 16) & 0xFF);
    const uint8_t dg = static_cast<uint8_t>((dst >> 8) & 0xFF);
    const uint8_t db = static_cast<uint8_t>(dst & 0xFF);

    const uint16_t inv = 255u - a;
    const uint8_t or_ = static_cast<uint8_t>((r * a + dr * inv + 127u) / 255u);
    const uint8_t og_ = static_cast<uint8_t>((g * a + dg * inv + 127u) / 255u);
    const uint8_t ob_ = static_cast<uint8_t>((b * a + db * inv + 127u) / 255u);
    return pack32(or_, og_, ob_);
}

static uint32_t nextUtf8Codepoint(std::string_view s, size_t &idx) {
    const unsigned char c0 = static_cast<unsigned char>(s[idx]);
    if (c0 < 0x80) {
        ++idx;
        return c0;
    }
    if ((c0 & 0xE0) == 0xC0 && idx + 1 < s.size()) {
        const uint32_t cp = ((c0 & 0x1F) << 6) | (static_cast<unsigned char>(s[idx + 1]) & 0x3F);
        idx += 2;
        return cp;
    }
    if ((c0 & 0xF0) == 0xE0 && idx + 2 < s.size()) {
        const uint32_t cp = ((c0 & 0x0F) << 12) |
                            ((static_cast<unsigned char>(s[idx + 1]) & 0x3F) << 6) |
                            (static_cast<unsigned char>(s[idx + 2]) & 0x3F);
        idx += 3;
        return cp;
    }
    if ((c0 & 0xF8) == 0xF0 && idx + 3 < s.size()) {
        const uint32_t cp = ((c0 & 0x07) << 18) |
                            ((static_cast<unsigned char>(s[idx + 1]) & 0x3F) << 12) |
                            ((static_cast<unsigned char>(s[idx + 2]) & 0x3F) << 6) |
                            (static_cast<unsigned char>(s[idx + 3]) & 0x3F);
        idx += 4;
        return cp;
    }
    ++idx;
    return '?';
}

static const FontGlyph *findGlyph(const BitmapFont &font, uint32_t cp) {
    int lo = 0;
    int hi = font.glyphCount - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        const uint32_t gcp = font.glyphs[mid].codepoint;
        if (gcp == cp) return &font.glyphs[mid];
        if (gcp < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    for (int i = 0; i < font.glyphCount; ++i) {
        if (font.glyphs[i].codepoint == '?') return &font.glyphs[i];
    }
    return font.glyphCount > 0 ? &font.glyphs[0] : nullptr;
}

void *Framebuffer::allocPixels(size_t bytes) const {
    if (bytes == 0) return nullptr;
    return alloc_.alloc ? alloc_.alloc(bytes) : std::malloc(bytes);
}

void Framebuffer::freePixels(void *p) const {
    if (!p) return;
    if (alloc_.free) alloc_.free(p);
    else std::free(p);
}

Framebuffer::Framebuffer(int width, int height, PixelFormat format, int stripHeight, PixelAllocator alloc)
    : alloc_(alloc), configuredStripH_(std::max(0, stripHeight)), format_(format) {
    resize(width, height, configuredStripH_);
}

Framebuffer::~Framebuffer() {
    freeBuffers();
}

Framebuffer::Framebuffer(Framebuffer &&other) noexcept
    : alloc_(other.alloc_),
      width_(other.width_),
      height_(other.height_),
      configuredStripH_(other.configuredStripH_),
      bufHeight_(other.bufHeight_),
      stripY_(other.stripY_),
      stripH_(other.stripH_),
      format_(other.format_),
      clip_(other.clip_),
      pixels565_(other.pixels565_),
      pixels32_(other.pixels32_),
      cap565_(other.cap565_),
      cap32_(other.cap32_) {
    other.pixels565_ = nullptr;
    other.pixels32_ = nullptr;
    other.cap565_ = 0;
    other.cap32_ = 0;
}

Framebuffer &Framebuffer::operator=(Framebuffer &&other) noexcept {
    if (this != &other) {
        freeBuffers();
        alloc_ = other.alloc_;
        width_ = other.width_;
        height_ = other.height_;
        configuredStripH_ = other.configuredStripH_;
        bufHeight_ = other.bufHeight_;
        stripY_ = other.stripY_;
        stripH_ = other.stripH_;
        format_ = other.format_;
        clip_ = other.clip_;
        pixels565_ = other.pixels565_;
        pixels32_ = other.pixels32_;
        cap565_ = other.cap565_;
        cap32_ = other.cap32_;
        other.pixels565_ = nullptr;
        other.pixels32_ = nullptr;
        other.cap565_ = 0;
        other.cap32_ = 0;
    }
    return *this;
}

void Framebuffer::freeBuffers() {
    freePixels(pixels565_);
    freePixels(pixels32_);
    pixels565_ = nullptr;
    pixels32_ = nullptr;
    cap565_ = 0;
    cap32_ = 0;
}

void Framebuffer::setFormat(PixelFormat format) {
    if (format_ != format) {
        format_ = format;
        resize(width_, height_, configuredStripH_);
    }
}

void Framebuffer::setStripCapacity(int stripHeight) {
    resize(width_, height_, std::max(0, stripHeight));
}

void Framebuffer::setStripWindow(int y0, int lineCount) {
    stripY_ = std::clamp(y0, 0, height_);
    const int maxLines = std::min(bufHeight_, height_ - stripY_);
    stripH_ = std::clamp(lineCount, 0, maxLines);
    resetClip();
}

void Framebuffer::resize(int width, int height, int stripHeight) {
    if (stripHeight >= 0) {
        configuredStripH_ = stripHeight;
    }
    width_ = std::max(1, width);
    height_ = std::max(1, height);
    bufHeight_ = (configuredStripH_ > 0 && configuredStripH_ < height_) ? configuredStripH_ : height_;
    stripY_ = 0;
    stripH_ = bufHeight_;
    const size_t count = static_cast<size_t>(width_) * static_cast<size_t>(bufHeight_);
    if (format_ == PixelFormat::RGB32) {
        freePixels(pixels565_);
        pixels565_ = nullptr;
        cap565_ = 0;
        if (count > cap32_ || cap32_ > count * 2) {
            freePixels(pixels32_);
            pixels32_ = static_cast<uint32_t *>(allocPixels(count * sizeof(uint32_t)));
            cap32_ = pixels32_ ? count : 0;
        }
        if (pixels32_) std::fill_n(pixels32_, count, 0xFF000000u);
    } else {
        freePixels(pixels32_);
        pixels32_ = nullptr;
        cap32_ = 0;
        if (count > cap565_ || cap565_ > count * 2) {
            freePixels(pixels565_);
            pixels565_ = static_cast<uint16_t *>(allocPixels(count * sizeof(uint16_t)));
            cap565_ = pixels565_ ? count : 0;
        }
        if (pixels565_) std::fill_n(pixels565_, count, uint16_t{0});
    }
    resetClip();
}

void Framebuffer::clear(Color c) {
    const size_t count = static_cast<size_t>(width_) * static_cast<size_t>(stripH_);
    if (format_ == PixelFormat::RGB32) {
        if (pixels32_) std::fill_n(pixels32_, count, pack32(c.r, c.g, c.b));
    } else {
        if (pixels565_) std::fill_n(pixels565_, count, c.toRgb565());
    }
}

void Framebuffer::setClip(const Rect &r) {
    const int x0 = std::max(0, r.x);
    const int y0 = std::max(stripY_, r.y);
    const int x1 = std::min(width_, r.x + r.w);
    const int y1 = std::min(stripY_ + stripH_, r.y + r.h);
    clip_ = {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
}

void Framebuffer::resetClip() {
    clip_ = {0, stripY_, width_, stripH_};
}

inline void Framebuffer::blendUnchecked(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const size_t idx = static_cast<size_t>(y - stripY_) * width_ + x;
    if (format_ == PixelFormat::RGB32) {
        pixels32_[idx] = blend32(pixels32_[idx], r, g, b, a);
    } else {
        pixels565_[idx] = blend565(pixels565_[idx], r, g, b, a);
    }
}

void Framebuffer::blendPixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return;
    if (x < clip_.x || y < clip_.y || x >= clip_.x + clip_.w || y >= clip_.y + clip_.h) return;
    blendUnchecked(x, y, r, g, b, a);
}

void Framebuffer::blit565(int x, int y, int w, int h, const uint16_t *src, int srcStride) {
    if (!src || w <= 0 || h <= 0 || clip_.empty()) return;
    const int x0 = std::max(clip_.x, x);
    const int y0 = std::max(clip_.y, y);
    const int x1 = std::min(clip_.x + clip_.w, x + w);
    const int y1 = std::min(clip_.y + clip_.h, y + h);
    if (x0 >= x1 || y0 >= y1) return;
    for (int yy = y0; yy < y1; ++yy) {
        const uint16_t *s = src + static_cast<size_t>(yy - y) * srcStride + (x0 - x);
        if (format_ == PixelFormat::RGB565) {
            uint16_t *d = &pixels565_[static_cast<size_t>(yy - stripY_) * width_ + x0];
            std::copy(s, s + (x1 - x0), d);
        } else {
            uint32_t *d = &pixels32_[static_cast<size_t>(yy - stripY_) * width_ + x0];
            for (int i = 0; i < x1 - x0; ++i) {
                const uint16_t p = s[i];
                const uint8_t r = static_cast<uint8_t>(((p >> 11) & 0x1F) * 255 / 31);
                const uint8_t g = static_cast<uint8_t>(((p >> 5) & 0x3F) * 255 / 63);
                const uint8_t b = static_cast<uint8_t>((p & 0x1F) * 255 / 31);
                d[i] = pack32(r, g, b);
            }
        }
    }
}

void Framebuffer::fillRect(const Rect &r, Color c) {
    if (!c.valid || c.a == 0 || r.empty() || clip_.empty()) return;
    const int x0 = std::max(clip_.x, r.x);
    const int y0 = std::max(clip_.y, r.y);
    const int x1 = std::min(clip_.x + clip_.w, r.x + r.w);
    const int y1 = std::min(clip_.y + clip_.h, r.y + r.h);
    if (x0 >= x1 || y0 >= y1) return;

    if (format_ == PixelFormat::RGB32) {
        if (c.a == 255) {
            const uint32_t px = pack32(c.r, c.g, c.b);
            for (int y = y0; y < y1; ++y) {
                uint32_t *row = &pixels32_[static_cast<size_t>(y - stripY_) * width_];
                std::fill(row + x0, row + x1, px);
            }
        } else {
            uint32_t lastDst = pixels32_[static_cast<size_t>(y0 - stripY_) * width_ + x0];
            uint32_t lastOut = blend32(lastDst, c.r, c.g, c.b, c.a);
            for (int y = y0; y < y1; ++y) {
                uint32_t *row = &pixels32_[static_cast<size_t>(y - stripY_) * width_];
                for (int x = x0; x < x1; ++x) {
                    const uint32_t d = row[x];
                    if (d != lastDst) {
                        lastDst = d;
                        lastOut = blend32(d, c.r, c.g, c.b, c.a);
                    }
                    row[x] = lastOut;
                }
            }
        }
        return;
    }

    if (c.a == 255) {
        const uint16_t px = c.toRgb565();
        for (int y = y0; y < y1; ++y) {
            uint16_t *row = &pixels565_[static_cast<size_t>(y - stripY_) * width_];
            std::fill(row + x0, row + x1, px);
        }
    } else {
        uint16_t lastDst = pixels565_[static_cast<size_t>(y0 - stripY_) * width_ + x0];
        uint16_t lastOut = blend565(lastDst, c.r, c.g, c.b, c.a);
        for (int y = y0; y < y1; ++y) {
            uint16_t *row = &pixels565_[static_cast<size_t>(y - stripY_) * width_];
            for (int x = x0; x < x1; ++x) {
                const uint16_t d = row[x];
                if (d != lastDst) {
                    lastDst = d;
                    lastOut = blend565(d, c.r, c.g, c.b, c.a);
                }
                row[x] = lastOut;
            }
        }
    }
}

void Framebuffer::fillCircle(float cx, float cy, float radius, Color c) {
    if (!c.valid || c.a == 0 || radius <= 0.0f || clip_.empty()) return;
    const int x0 = std::max(clip_.x, static_cast<int>(std::floor(cx - radius - 1.0f)));
    const int y0 = std::max(clip_.y, static_cast<int>(std::floor(cy - radius - 1.0f)));
    const int x1 = std::min(clip_.x + clip_.w - 1, static_cast<int>(std::ceil(cx + radius + 1.0f)));
    const int y1 = std::min(clip_.y + clip_.h - 1, static_cast<int>(std::ceil(cy + radius + 1.0f)));
    if (x0 > x1 || y0 > y1) return;

    const float inR = std::max(0.0f, radius - 0.5f);
    const float outR = radius + 0.5f;
    const float inR2 = inR * inR;
    const float outR2 = outR * outR;

    for (int y = y0; y <= y1; ++y) {
        const float dy = (static_cast<float>(y) + 0.5f) - cy;
        const float dy2 = dy * dy;
        for (int x = x0; x <= x1; ++x) {
            const float dx = (static_cast<float>(x) + 0.5f) - cx;
            const float dist2 = dx * dx + dy2;
            if (dist2 <= inR2) {
                blendUnchecked(x, y, c.r, c.g, c.b, c.a);
            } else if (dist2 < outR2) {
                const float cov = outR - std::sqrt(dist2);
                const uint8_t aa = static_cast<uint8_t>(std::clamp(cov, 0.0f, 1.0f) * c.a);
                blendUnchecked(x, y, c.r, c.g, c.b, aa);
            }
        }
    }
}

void Framebuffer::fillPie(float cx, float cy, float radius, float frac, Color bg, Color fg) {
    if (radius <= 0.0f || clip_.empty()) return;
    const bool hasBg = bg.valid && bg.a > 0;
    const bool hasFg = fg.valid && fg.a > 0;
    if (!hasBg && !hasFg) return;

    frac = std::clamp(frac, 0.0f, 1.0f);
    if (frac <= 0.0f) {
        if (hasBg) fillCircle(cx, cy, radius, bg);
        return;
    }
    if (frac >= 1.0f) {
        if (hasFg) fillCircle(cx, cy, radius, fg);
        return;
    }

    const int x0 = std::max(clip_.x, static_cast<int>(std::floor(cx - radius - 1.0f)));
    const int y0 = std::max(clip_.y, static_cast<int>(std::floor(cy - radius - 1.0f)));
    const int x1 = std::min(clip_.x + clip_.w - 1, static_cast<int>(std::ceil(cx + radius + 1.0f)));
    const int y1 = std::min(clip_.y + clip_.h - 1, static_cast<int>(std::ceil(cy + radius + 1.0f)));
    if (x0 > x1 || y0 > y1) return;

    constexpr float kTwoPi = 6.28318530717958647692f;
    const float sweep = frac * kTwoPi;
    const float cosS = std::cos(sweep);
    const float sinS = std::sin(sweep);
    const bool reflex = frac > 0.5f;

    const float inR = std::max(0.0f, radius - 0.5f);
    const float outR = radius + 0.5f;
    const float inR2 = inR * inR;
    const float outR2 = outR * outR;

    const float bgA = hasBg ? static_cast<float>(bg.a) : 0.0f;
    const float fgA = hasFg ? static_cast<float>(fg.a) : 0.0f;

    for (int y = y0; y <= y1; ++y) {
        const float dy = (static_cast<float>(y) + 0.5f) - cy;
        const float dy2 = dy * dy;
        for (int x = x0; x <= x1; ++x) {
            const float dx = (static_cast<float>(x) + 0.5f) - cx;
            const float dist2 = dx * dx + dy2;
            if (dist2 >= outR2) continue;

            const float dist = std::sqrt(dist2);
            const float cCov = (dist2 <= inR2) ? 1.0f : std::clamp(outR - dist, 0.0f, 1.0f);
            // Exact signed distance to the two half-line rays starting at (cx, cy):
            // ray 0 at 12 o'clock is (0, -1); ray 1 at `sweep` is (sinS, -cosS).
            // Points behind a ray measure distance to the origin (not the infinite line),
            // preventing a thin vertical leak down to 6 o'clock when frac is near 0 or 1.
            const float s0 = dx;
            const float s1 = -dx * cosS - dy * sinS;
            const bool inside = reflex ? (s0 >= 0.0f || s1 >= 0.0f) : (s0 >= 0.0f && s1 >= 0.0f);
            const float t0 = -dy;
            const float t1 = dx * sinS - dy * cosS;
            const float d0 = (t0 >= 0.0f) ? std::fabs(s0) : dist;
            const float d1 = (t1 >= 0.0f) ? std::fabs(s1) : dist;
            const float edgeDist = std::min(d0, d1);
            const float wCov = std::clamp((inside ? edgeDist : -edgeDist) + 0.5f, 0.0f, 1.0f);

            const float wBg = (1.0f - wCov) * bgA;
            const float wFg = wCov * fgA;
            const float wSum = wBg + wFg;
            if (wSum <= 0.0f) continue;

            const uint8_t a = static_cast<uint8_t>(std::clamp(wSum * cCov + 0.5f, 0.0f, 255.0f));
            if (a == 0) continue;
            const float inv = 1.0f / wSum;
            const uint8_t r = static_cast<uint8_t>(std::clamp((bg.r * wBg + fg.r * wFg) * inv + 0.5f, 0.0f, 255.0f));
            const uint8_t g = static_cast<uint8_t>(std::clamp((bg.g * wBg + fg.g * wFg) * inv + 0.5f, 0.0f, 255.0f));
            const uint8_t b = static_cast<uint8_t>(std::clamp((bg.b * wBg + fg.b * wFg) * inv + 0.5f, 0.0f, 255.0f));
            blendUnchecked(x, y, r, g, b, a);
        }
    }
}

static void computeTargetSpanSizes(const NinePatchSpan *spans, int count, int targetTotal, int *sizes) {
    int fixedTotal = 0;
    int stretchSrcTotal = 0;
    for (int i = 0; i < count; ++i) {
        if (spans[i].stretch) {
            stretchSrcTotal += spans[i].length;
            sizes[i] = 0;
        } else {
            fixedTotal += spans[i].length;
            sizes[i] = spans[i].length;
        }
    }
    const int remaining = std::max(0, targetTotal - fixedTotal);
    if (stretchSrcTotal <= 0) return;

    int assigned = 0;
    int lastStretch = -1;
    for (int i = 0; i < count; ++i) {
        if (spans[i].stretch) {
            lastStretch = i;
            const int s = (remaining * spans[i].length) / stretchSrcTotal;
            sizes[i] = s;
            assigned += s;
        }
    }
    if (lastStretch >= 0 && assigned < remaining) sizes[lastStretch] += (remaining - assigned);
}

void Framebuffer::drawNinePatch(const Rect &r, const NinePatchAsset &np) {
    if (r.empty() || clip_.empty() || !np.rgba || np.xSpanCount <= 0 || np.ySpanCount <= 0) return;
    if (r.x >= clip_.x + clip_.w || r.x + r.w <= clip_.x ||
        r.y >= clip_.y + clip_.h || r.y + r.h <= clip_.y) return;
    if (np.xSpanCount > 16 || np.ySpanCount > 16) return;

    int xSizes[16];
    int ySizes[16];
    computeTargetSpanSizes(np.xSpans, np.xSpanCount, r.w, xSizes);
    computeTargetSpanSizes(np.ySpans, np.ySpanCount, r.h, ySizes);

    int dy = r.y;
    for (int yi = 0; yi < np.ySpanCount; ++yi) {
        const int dstH = ySizes[yi];
        const auto &ys = np.ySpans[yi];
        if (dstH > 0) {
            int dx = r.x;
            for (int xi = 0; xi < np.xSpanCount; ++xi) {
                const int dstW = xSizes[xi];
                const auto &xs = np.xSpans[xi];
                if (dstW > 0 && xs.length > 0 && ys.length > 0) {
                    const int cx0 = std::max(clip_.x, dx);
                    const int cy0 = std::max(clip_.y, dy);
                    const int cx1 = std::min(clip_.x + clip_.w, dx + dstW);
                    const int cy1 = std::min(clip_.y + clip_.h, dy + dstH);
                    if (cx0 < cx1 && cy0 < cy1) {
                        // Fast path: check if all source texels in this 9-patch cell are identical
                        // (true for 100% of stretched center fills & straight border spans!).
                        const size_t off0 = (static_cast<size_t>(ys.start) * np.width + xs.start) * 4;
                        const uint8_t r0 = np.rgba[off0];
                        const uint8_t g0 = np.rgba[off0 + 1];
                        const uint8_t b0 = np.rgba[off0 + 2];
                        const uint8_t a0 = np.rgba[off0 + 3];
                        bool uniform = true;
                        if (xs.length > 1 || ys.length > 1) {
                            for (int ty = 0; ty < ys.length && uniform; ++ty) {
                                const size_t rowBase = (static_cast<size_t>(ys.start + ty) * np.width + xs.start) * 4;
                                for (int tx = 0; tx < xs.length; ++tx) {
                                    const uint8_t *p = &np.rgba[rowBase + static_cast<size_t>(tx) * 4];
                                    if (p[0] != r0 || p[1] != g0 || p[2] != b0 || p[3] != a0) {
                                        uniform = false;
                                        break;
                                    }
                                }
                            }
                        }
                        if (uniform) {
                            if (a0 > 0) {
                                fillRect({cx0, cy0, cx1 - cx0, cy1 - cy0}, Color::rgba(r0, g0, b0, a0));
                            }
                        } else {
                            for (int py = cy0; py < cy1; ++py) {
                                const int sy = ys.start + ((py - dy) * ys.length) / dstH;
                                const size_t syBase = static_cast<size_t>(sy) * np.width;
                                for (int px = cx0; px < cx1; ++px) {
                                    const int sx = xs.start + ((px - dx) * xs.length) / dstW;
                                    const size_t off = (syBase + sx) * 4;
                                    const uint8_t a = np.rgba[off + 3];
                                    if (a > 0) {
                                        blendUnchecked(px, py, np.rgba[off], np.rgba[off + 1], np.rgba[off + 2], a);
                                    }
                                }
                            }
                        }
                    }
                }
                dx += dstW;
            }
        }
        dy += dstH;
    }
}

void Framebuffer::drawIcon(int x, int y, const IconAsset &icon, Color tint) {
    if (!icon.alpha || icon.size <= 0 || !tint.valid || tint.a == 0 || clip_.empty()) return;
    if (x >= clip_.x + clip_.w || x + icon.size <= clip_.x ||
        y >= clip_.y + clip_.h || y + icon.size <= clip_.y) return;
    for (int iy = 0; iy < icon.size; ++iy) {
        const int py = y + iy;
        if (py < clip_.y || py >= clip_.y + clip_.h) continue;
        for (int ix = 0; ix < icon.size; ++ix) {
            const int px = x + ix;
            if (px < clip_.x || px >= clip_.x + clip_.w) continue;
            const uint8_t mask = icon.alpha[iy * icon.size + ix];
            if (mask > 0) {
                const uint8_t a = static_cast<uint8_t>((mask * tint.a) / 255u);
                blendUnchecked(px, py, tint.r, tint.g, tint.b, a);
            }
        }
    }
}

int Framebuffer::measureText(const BitmapFont &font, std::string_view utf8) const {
    int w = 0;
    size_t idx = 0;
    while (idx < utf8.size()) {
        const uint32_t cp = nextUtf8Codepoint(utf8, idx);
        if (const FontGlyph *g = findGlyph(font, cp)) w += g->advance;
    }
    return w;
}

size_t Framebuffer::elidedLength(const BitmapFont &font, std::string_view utf8, int maxWidth, bool &ellipsis) const {
    ellipsis = false;
    if (maxWidth <= 0) return 0;
    if (measureText(font, utf8) <= maxWidth) return utf8.size();

    const int ellW = measureText(font, "...");
    if (ellW >= maxWidth) return 0;

    int curW = 0;
    size_t idx = 0, kept = 0;
    while (idx < utf8.size()) {
        const uint32_t cp = nextUtf8Codepoint(utf8, idx);
        const FontGlyph *g = findGlyph(font, cp);
        const int adv = g ? g->advance : 0;
        if (curW + adv + ellW > maxWidth) break;
        kept = idx;
        curW += adv;
    }
    ellipsis = true;
    return kept;
}

std::string Framebuffer::elideText(const BitmapFont &font, std::string_view utf8, int maxWidth) const {
    bool ellipsis = false;
    std::string out(utf8.substr(0, elidedLength(font, utf8, maxWidth, ellipsis)));
    if (ellipsis) out += "...";
    return out;
}

void Framebuffer::drawText(const Rect &r,
                           const BitmapFont &font,
                           std::string_view utf8,
                           Color color,
                           uint8_t align,
                           int xOffset) {
    if (utf8.empty() || !color.valid || color.a == 0 || r.empty() || clip_.empty()) return;

    const int textW = (align & (AlignRight | AlignHCenter)) ? measureText(font, utf8) : 0;
    int penX = r.x;
    if (align & AlignRight) penX = r.x + r.w - textW;
    else if (align & AlignHCenter) penX = r.x + (r.w - textW) / 2;
    penX += xOffset;

    int lineTop = r.y;
    if (align & AlignBottom) lineTop = r.y + r.h - font.lineHeight;
    else if (align & AlignVCenter) lineTop = r.y + (r.h - font.lineHeight) / 2;

    size_t idx = 0;
    while (idx < utf8.size()) {
        const uint32_t cp = nextUtf8Codepoint(utf8, idx);
        const FontGlyph *g = findGlyph(font, cp);
        if (!g) continue;

        const uint8_t *src = font.alphaData + g->dataOffset;
        const int gx0 = penX + g->xOffset;
        const int gy0 = lineTop + g->yOffset;
        if (gy0 + g->height > clip_.y && gy0 < clip_.y + clip_.h &&
            gx0 + g->width > clip_.x && gx0 < clip_.x + clip_.w) {
            for (int row = 0; row < g->height; ++row) {
                const int py = gy0 + row;
                if (py < clip_.y || py >= clip_.y + clip_.h) continue;
                for (int col = 0; col < g->width; ++col) {
                    const int px = gx0 + col;
                    if (px < clip_.x || px >= clip_.x + clip_.w) continue;
                    const uint8_t alpha = src[row * g->width + col];
                    if (alpha > 0) {
                        const uint8_t a = static_cast<uint8_t>((alpha * color.a) / 255u);
                        blendUnchecked(px, py, color.r, color.g, color.b, a);
                    }
                }
            }
        }
        penX += g->advance;
    }
}

}  // namespace yad
