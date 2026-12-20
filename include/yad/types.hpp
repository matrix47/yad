#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace yad {

// Optional allocator hooks for Framebuffer pixel storage (defaults to std::malloc / std::free).
struct PixelAllocator {
    void *(*alloc)(size_t) = nullptr;
    void (*free)(void *) = nullptr;
};

struct Color {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t a = 255;
    bool valid = true;

    static Color invalid() {
        Color c;
        c.valid = false;
        return c;
    }

    static Color rgba(uint8_t r_, uint8_t g_, uint8_t b_, uint8_t a_ = 255) {
        return {r_, g_, b_, a_, true};
    }

    static Color fromHex(std::string_view hex, const Color &fallback = Color::invalid()) {
        if (hex.empty()) return fallback;
        size_t start = (hex[0] == '#') ? 1 : 0;
        const size_t len = hex.size() - start;
        if (len != 6 && len != 8) return fallback;
        char digits[9];
        hex.copy(digits, len, start);
        digits[len] = '\0';
        char *end = nullptr;
        const uint32_t v = static_cast<uint32_t>(std::strtoul(digits, &end, 16));
        if (!end || *end != '\0') return fallback;
        if (len == 6) {
            return {
                static_cast<uint8_t>((v >> 16) & 0xFF),
                static_cast<uint8_t>((v >> 8) & 0xFF),
                static_cast<uint8_t>(v & 0xFF),
                255,
                true
            };
        }
        return {
            static_cast<uint8_t>((v >> 24) & 0xFF),
            static_cast<uint8_t>((v >> 16) & 0xFF),
            static_cast<uint8_t>((v >> 8) & 0xFF),
            static_cast<uint8_t>(v & 0xFF),
            true
        };
    }

    uint16_t toRgb565() const {
        return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    }

    bool operator==(const Color &o) const {
        return valid == o.valid && r == o.r && g == o.g && b == o.b && a == o.a;
    }
    bool operator!=(const Color &o) const { return !(*this == o); }
};

struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    int right() const { return x + w - 1; }
    int bottom() const { return y + h - 1; }
    bool empty() const { return w <= 0 || h <= 0; }
};

struct Margins {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    Margins operator+(const Margins &o) const {
        return {left + o.left, top + o.top, right + o.right, bottom + o.bottom};
    }
};

enum AlignFlags : uint8_t {
    AlignLeft    = 1 << 0,
    AlignRight   = 1 << 1,
    AlignHCenter = 1 << 2,
    AlignTop     = 1 << 3,
    AlignBottom  = 1 << 4,
    AlignVCenter = 1 << 5,
    AlignHMask   = AlignLeft | AlignRight | AlignHCenter,
    AlignVMask   = AlignTop | AlignBottom | AlignVCenter,
    AlignCenter  = AlignHCenter | AlignVCenter
};

struct SizeSpec {
    enum class Mode {
        Stretch,
        FixedPx,
        Percent
    };
    Mode mode = Mode::Stretch;
    double value = 1.0;
};

// A snapshot value is a number, a bool, or empty (present without a value, e.g. an unavailable
// Home Assistant entity). There are no strings: text is formatted by the card that shows it.
struct SnapshotValue {
    enum class Type : uint8_t { None, Double, Bool };
    Type type = Type::None;
    bool bVal = false;
    double dVal = 0.0;

    static SnapshotValue fromDouble(double v) {
        SnapshotValue out;
        out.type = Type::Double;
        out.dVal = v;
        return out;
    }
    static SnapshotValue fromBool(bool v) {
        SnapshotValue out;
        out.type = Type::Bool;
        out.bVal = v;
        return out;
    }

    double asDouble(double fallback = 0.0, bool *ok = nullptr) const {
        if (type == Type::Double) {
            if (ok) *ok = true;
            return dVal;
        }
        if (type == Type::Bool) {
            if (ok) *ok = true;
            return bVal ? 1.0 : 0.0;
        }
        if (ok) *ok = false;
        return fallback;
    }

    bool asBool(bool fallback = false) const {
        if (type == Type::Bool) return bVal;
        if (type == Type::Double) return dVal != 0.0;
        return fallback;
    }

    bool operator==(const SnapshotValue &o) const {
        if (type != o.type) return false;
        switch (type) {
            case Type::None: return true;
            case Type::Double: return dVal == o.dVal;
            case Type::Bool: return bVal == o.bVal;
        }
        return false;
    }
    bool operator!=(const SnapshotValue &o) const { return !(*this == o); }
};

// Several disks or mountpoints a card shows as one, e.g. "disk": "/+/mnt/data". The provider
// publishes disk.<name>.{used_pct,used_gb,total_gb,rd_bps,wr_bps,max_bps}, counting each
// filesystem (space) and each physical disk (throughput) once, however many items name it.
struct DiskSum {
    std::string name;                // the items joined by '+': "/+/mnt/data"
    std::vector<std::string> items;  // "/", "/mnt/data"
};

using KeyId = int32_t;  // a key's index in its KeyTable; -1: none

// The snapshot keys a dashboard reads, fixed when its config is set (DashboardView builds it from
// every card of every page). Keys are packed in one buffer and found through a hash index, so a
// lookup never allocates.
class KeyTable {
public:
    // The key's id, adding it first if needed (only while the table is built).
    KeyId add(std::string_view key);
    // The key's id, or -1.
    KeyId find(std::string_view key) const;
    size_t size() const { return offsets_.size() - 1; }
    std::string_view key(KeyId id) const {
        return std::string_view(chars_.data() + offsets_[id], offsets_[id + 1] - offsets_[id]);
    }

    // A subset (the keys starting with prefix) remembers its parent and each key's id there.
    const KeyTable *parent() const { return parent_.get(); }
    KeyId parentId(KeyId id) const { return parentIds_[id]; }
    friend std::shared_ptr<const KeyTable> keySubset(const std::shared_ptr<const KeyTable> &table, std::string_view prefix);

private:
    void rehash(size_t slotCount);
    std::vector<char> chars_;
    std::vector<uint32_t> offsets_{0};
    std::vector<KeyId> slots_;  // open addressing: id + 1, 0 = empty
    std::shared_ptr<const KeyTable> parent_;
    std::vector<KeyId> parentIds_;
};

std::shared_ptr<const KeyTable> keySubset(const std::shared_ptr<const KeyTable> &table, std::string_view prefix);

// Values by key. With a key table (useKeys) it holds just those keys, ignores any other key it is
// given, and never allocates after; without one it grows a table of its own as keys are set
// (tests and tools).
class Snapshot {
public:
    Snapshot();
    explicit Snapshot(std::shared_ptr<const KeyTable> keys) { useKeys(std::move(keys)); }
    Snapshot(Snapshot &&) = default;
    Snapshot &operator=(Snapshot &&) = default;
    Snapshot(const Snapshot &) = delete;
    Snapshot &operator=(const Snapshot &) = delete;

    // Switches to `keys`, keeping the values of the keys both tables have.
    void useKeys(std::shared_ptr<const KeyTable> keys);
    const KeyTable *keyTable() const { return keys_.get(); }
    const std::shared_ptr<const KeyTable> &keyTablePtr() const { return keys_; }

    void set(std::string_view key, double v) { setIfChanged(key, SnapshotValue::fromDouble(v)); }
    void set(std::string_view key, bool v) { setIfChanged(key, SnapshotValue::fromBool(v)); }
    // No text values; without these a string literal would silently become a bool.
    void set(std::string_view key, const std::string &v) = delete;
    void set(std::string_view key, const char *v) = delete;

    // True if the key was missing or held another value.
    bool setIfChanged(std::string_view key, const SnapshotValue &val) { return setIfChanged(slotFor(key), val); }
    bool setIfChanged(KeyId id, const SnapshotValue &val);

    const SnapshotValue *find(KeyId id) const {
        return (id >= 0 && static_cast<size_t>(id) < present_.size() && present_[id]) ? &vals_[id] : nullptr;
    }
    const SnapshotValue *find(std::string_view key) const { return find(keys_->find(key)); }
    bool contains(KeyId id) const { return find(id) != nullptr; }
    bool contains(std::string_view key) const { return find(key) != nullptr; }

    double getDouble(KeyId id, double fallback = 0.0, bool *ok = nullptr) const {
        if (const SnapshotValue *v = find(id)) return v->asDouble(fallback, ok);
        if (ok) *ok = false;
        return fallback;
    }
    double getDouble(std::string_view key, double fallback = 0.0, bool *ok = nullptr) const {
        return getDouble(keys_->find(key), fallback, ok);
    }
    bool getBool(KeyId id, bool fallback = false) const {
        const SnapshotValue *v = find(id);
        return v ? v->asBool(fallback) : fallback;
    }
    bool getBool(std::string_view key, bool fallback = false) const { return getBool(keys_->find(key), fallback); }

    void clear();
    void erase(std::string_view key) { erase(keys_->find(key)); }
    void erase(KeyId id) {
        if (id >= 0 && static_cast<size_t>(id) < present_.size()) present_[id] = 0;
    }
    void erasePrefix(std::string_view prefix);

    // Sets every key `other` holds (and this snapshot knows).
    void mergeFrom(const Snapshot &other);
    // Removes every key `other` holds.
    void eraseKeysOf(const Snapshot &other);

    // fn(std::string_view key, const SnapshotValue &value) for each key held.
    template <typename Fn>
    void forEach(Fn &&fn) const {
        for (size_t i = 0; i < present_.size(); ++i) {
            if (present_[i]) fn(keys_->key(static_cast<KeyId>(i)), vals_[i]);
        }
    }

private:
    KeyId slotFor(std::string_view key);
    // This snapshot's id for `other`'s key id.
    KeyId mapId(const Snapshot &other, KeyId id) const;

    std::shared_ptr<const KeyTable> keys_;
    std::shared_ptr<KeyTable> own_;  // set while the snapshot grows its own table
    std::vector<SnapshotValue> vals_;
    std::vector<uint8_t> present_;
};

}  // namespace yad
