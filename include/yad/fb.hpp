#pragma once

#include "yad/assets.hpp"
#include "yad/types.hpp"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace yad {

enum class PixelFormat {
    RGB565,
    RGB32  // 0xFFRRGGBB in native uint32_t (matches QImage::Format_RGB32 / SDL_PIXELFORMAT_ARGB8888)
};

class Framebuffer {
public:
    // stripHeight == 0 allocates the full width*height framebuffer.
    // stripHeight > 0 allocates only width*min(height, stripHeight) rows in RAM for
    // scanline / strip-by-strip rendering on memory-constrained MCUs.
    Framebuffer(int width = 320,
                int height = 240,
                PixelFormat format = PixelFormat::RGB32,
                int stripHeight = 0,
                PixelAllocator alloc = {});
    ~Framebuffer();
    Framebuffer(const Framebuffer &) = delete;
    Framebuffer &operator=(const Framebuffer &) = delete;
    Framebuffer(Framebuffer &&other) noexcept;
    Framebuffer &operator=(Framebuffer &&other) noexcept;

    void resize(int width, int height, int stripHeight = -1);
    void setStripCapacity(int stripHeight);
    void setStripWindow(int y0, int lineCount);
    void setFormat(PixelFormat format);
    PixelFormat format() const { return format_; }

    int width() const { return width_; }
    int height() const { return height_; }
    int bufferHeight() const { return bufHeight_; }
    int stripY() const { return stripY_; }
    int stripHeight() const { return stripH_; }
    bool isStripMode() const { return bufHeight_ < height_; }

    const uint16_t *data565() const { return pixels565_; }
    uint16_t *data565() { return pixels565_; }
    const uint32_t *data32() const { return pixels32_; }
    uint32_t *data32() { return pixels32_; }
    const void *rawData() const {
        return (format_ == PixelFormat::RGB32) ? static_cast<const void *>(pixels32_)
                                               : static_cast<const void *>(pixels565_);
    }
    int strideBytes() const {
        return width_ * static_cast<int>(format_ == PixelFormat::RGB32 ? sizeof(uint32_t) : sizeof(uint16_t));
    }

    void clear(Color c);
    void setClip(const Rect &r);
    void resetClip();
    Rect clip() const { return clip_; }

    void blendPixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a);
    void fillRect(const Rect &r, Color c);
    void fillCircle(float cx, float cy, float radius, Color c);
    // Filled pie chart centred at (cx, cy): background disc `bg`, clockwise wedge from 12 o'clock
    // covering `frac` in [0, 1] drawn in `fg`. Anti-aliased on outer and wedge edges.
    void fillPie(float cx, float cy, float radius, float frac, Color bg, Color fg);
    void drawNinePatch(const Rect &r, const NinePatchAsset &np);
    void drawIcon(int x, int y, const IconAsset &icon, Color tint);
    // Opaque copy of an RGB565 image (srcStride in pixels) with its top-left at (x, y), clipped.
    void blit565(int x, int y, int w, int h, const uint16_t *src, int srcStride);

    int measureText(const BitmapFont &font, std::string_view utf8) const;
    void drawText(const Rect &r,
                  const BitmapFont &font,
                  std::string_view utf8,
                  Color color,
                  uint8_t align,
                  int xOffset = 0);
    // utf8 cut to fit maxWidth, "..." appended when it had to be cut.
    std::string elideText(const BitmapFont &font, std::string_view utf8, int maxWidth) const;
    // elideText without the copy: how many bytes of utf8 it keeps, and whether "..." follows.
    size_t elidedLength(const BitmapFont &font, std::string_view utf8, int maxWidth, bool &ellipsis) const;

private:
    void blendUnchecked(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a);
    void *allocPixels(size_t bytes) const;
    void freePixels(void *p) const;
    void freeBuffers();

    PixelAllocator alloc_;

    int width_ = 0;
    int height_ = 0;
    int configuredStripH_ = 0;
    int bufHeight_ = 0;
    int stripY_ = 0;
    int stripH_ = 0;
    PixelFormat format_ = PixelFormat::RGB32;
    Rect clip_;
    uint16_t *pixels565_ = nullptr;
    uint32_t *pixels32_ = nullptr;
    size_t cap565_ = 0;
    size_t cap32_ = 0;
};

}  // namespace yad
