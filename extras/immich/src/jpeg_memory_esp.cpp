// esp_new_jpeg's memory, from an arena reserved once instead of the heap.
//
// The decoder is a prebuilt library that allocates its working memory per decoder instance through
// jpeg_calloc_inner / jpeg_calloc_align_inner (internal RAM preferred, PSRAM as fallback) and frees
// all of it when the instance is closed. The linker redirects those calls here (--wrap, see
// CMakeLists.txt): blocks come from a bump arena, and once every block is freed the arena starts
// over. A decode of an image W pixels wide takes W x 96 bytes of row buffers (up to W x 192 for
// some scale factors) plus ~20 KB of tables (measured on esp_new_jpeg 1.0.2). Anything the arena cannot hold goes to the heap as
// before, and is counted.
//
// The arena is in PSRAM. The decoder prefers internal RAM, but its row buffers are larger than
// any free internal block on these boards, and its tables in internal RAM only made decoding ~15%
// faster (~110 ms for a 640x480 photo on the ESP32-S3) for 24 KB of internal RAM held for good.
#if defined(ESP_PLATFORM)

#include "jpeg_decode.hpp"

#include "esp_heap_caps.h"

#include <cstdint>
#include <cstring>

namespace yad::immich {
namespace {

uint8_t *s_base = nullptr;
size_t s_size = 0;
size_t s_used = 0;
int s_live = 0;  // arena blocks not yet freed
unsigned s_spills = 0;

void *take(size_t n, size_t align) {
    if (!s_base) return nullptr;
    if (align == 0) align = 16;
    if ((align & (align - 1)) != 0) return nullptr;
    if (align < 16) align = 16;
    const uintptr_t base = reinterpret_cast<uintptr_t>(s_base);
    const uintptr_t cur = base + s_used;
    const uintptr_t aligned = (cur + align - 1) & ~(align - 1);
    if (aligned < cur) return nullptr;
    const size_t at = static_cast<size_t>(aligned - base);
    const size_t need = n ? n : 1;
    if (at > s_size || need > s_size - at) return nullptr;
    s_used = at + need;
    ++s_live;
    void *p = s_base + at;
    if (n) std::memset(p, 0, n);
    return p;
}

bool give(void *p) {
    const auto *b = static_cast<const uint8_t *>(p);
    if (!s_base || b < s_base || b >= s_base + s_size) return false;
    if (--s_live <= 0) {
        s_live = 0;
        s_used = 0;
    }
    return true;
}

}  // namespace

bool jpegArenaReserve(size_t bytes) {
    if (bytes <= s_size) return true;
    if (s_base) return false;  // reserved once
    void *p = heap_caps_aligned_alloc(16, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_aligned_alloc(16, bytes, MALLOC_CAP_8BIT);
    if (!p) return false;
    s_base = static_cast<uint8_t *>(p);
    s_size = bytes;
    return true;
}

unsigned jpegArenaSpills() { return s_spills; }

}  // namespace yad::immich

using yad::immich::give;
using yad::immich::take;

extern "C" {
void *__real_jpeg_calloc_inner(size_t size);
void *__real_jpeg_calloc_align_inner(size_t size, int aligned);
void __real_jpeg_free(void *p);
void __real_jpeg_free_align(void *p);

void *__wrap_jpeg_calloc_inner(size_t size) {
    if (void *p = take(size, 16)) return p;
    ++yad::immich::s_spills;
    return __real_jpeg_calloc_inner(size);
}

void *__wrap_jpeg_calloc_align_inner(size_t size, int aligned) {
    if (void *p = take(size, aligned > 0 ? static_cast<size_t>(aligned) : 16)) return p;
    ++yad::immich::s_spills;
    return __real_jpeg_calloc_align_inner(size, aligned);
}

void __wrap_jpeg_free(void *p) {
    if (p && !give(p)) __real_jpeg_free(p);
}

void __wrap_jpeg_free_align(void *p) {
    if (p && !give(p)) __real_jpeg_free_align(p);
}
}

#endif
