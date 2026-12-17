#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace yad {

// A bump allocator: one block reserved up front, handed out in pieces and taken back all at once
// (reset). A request the block cannot meet comes from the heap and is counted in spilled(), so a
// block that is too small shows up as allocations instead of a failure. An arena with no block
// measures: everything spills, and spilled() is the block a build needs (laid out the same).
// Only trivially destructible types live here: reset() runs no destructors.
class Arena {
public:
    Arena() = default;
    ~Arena() { release(); }
    Arena(const Arena &) = delete;
    Arena &operator=(const Arena &) = delete;

    // Frees everything, then allocates a block of `bytes` (none for 0).
    void reserve(size_t bytes) {
        release();
        if (bytes > 0) {
            block_ = static_cast<char *>(std::malloc(bytes));
            cap_ = block_ ? bytes : 0;
        }
    }
    void release() {
        reset();
        std::free(block_);
        block_ = nullptr;
        cap_ = 0;
        std::vector<void *>().swap(spills_);
    }
    // Takes back every piece.
    void reset() {
        for (void *p : spills_) std::free(p);
        spills_.clear();
        used_ = 0;
        spilled_ = 0;
    }

    // align: a power of two, at most alignof(std::max_align_t) (what a spill's malloc gives).
    void *alloc(size_t size, size_t align) {
        if (align == 0 || (align & (align - 1)) != 0 || align > alignof(std::max_align_t)) std::abort();
        if (size == 0) size = 1;
        const size_t at = (used_ + align - 1) & ~(align - 1);
        if (block_ && at >= used_ && at <= cap_ && size <= cap_ - at) {
            used_ = at + size;
            return block_ + at;
        }
        void *p = std::malloc(size);
        if (!p) std::abort();  // out of memory: nothing to fall back to
        spills_.push_back(p);
        // Measured as if laid out in a block: aligned, then the piece.
        spilled_ = ((spilled_ + align - 1) & ~(align - 1)) + size;
        return p;
    }

    template <typename T, typename... Args>
    T *make(Args &&...args) {
        static_assert(std::is_trivially_destructible<T>::value, "the arena runs no destructors");
        static_assert(alignof(T) <= alignof(std::max_align_t), "a spill's malloc must align it");
        return new (alloc(sizeof(T), alignof(T))) T(std::forward<Args>(args)...);
    }
    // n value-initialized Ts; null for none.
    template <typename T>
    T *array(size_t n) {
        static_assert(std::is_trivially_destructible<T>::value, "the arena runs no destructors");
        static_assert(alignof(T) <= alignof(std::max_align_t), "a spill's malloc must align it");
        if (n == 0) return nullptr;
        if (n > SIZE_MAX / sizeof(T)) std::abort();
        T *p = static_cast<T *>(alloc(sizeof(T) * n, alignof(T)));
        for (size_t i = 0; i < n; ++i) new (p + i) T();
        return p;
    }

    size_t capacity() const { return cap_; }
    size_t used() const { return used_; }
    size_t spilled() const { return spilled_; }

private:
    char *block_ = nullptr;
    size_t cap_ = 0;
    size_t used_ = 0;
    size_t spilled_ = 0;
    std::vector<void *> spills_;
};

}  // namespace yad
