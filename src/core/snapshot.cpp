#include "yad/types.hpp"

#include <algorithm>

namespace yad {

namespace {

uint32_t hashKey(std::string_view s) {
    uint32_t h = 2166136261u;  // FNV-1a
    for (const char c : s) {
        h ^= static_cast<uint8_t>(c);
        h *= 16777619u;
    }
    return h;
}

}  // namespace

// --- KeyTable -------------------------------------------------------------------------------

KeyId KeyTable::find(std::string_view key) const {
    if (slots_.empty()) return -1;
    const size_t mask = slots_.size() - 1;
    for (size_t i = hashKey(key) & mask;; i = (i + 1) & mask) {
        const KeyId slot = slots_[i];
        if (slot == 0) return -1;
        if (this->key(slot - 1) == key) return slot - 1;
    }
}

KeyId KeyTable::add(std::string_view key) {
    if (const KeyId id = find(key); id >= 0) return id;
    const KeyId id = static_cast<KeyId>(size());
    chars_.insert(chars_.end(), key.begin(), key.end());
    offsets_.push_back(static_cast<uint32_t>(chars_.size()));
    if ((size() + 1) * 2 > slots_.size()) {
        rehash(std::max<size_t>(16, slots_.size() * 2));
    } else {
        const size_t mask = slots_.size() - 1;
        size_t i = hashKey(key) & mask;
        while (slots_[i] != 0) i = (i + 1) & mask;
        slots_[i] = id + 1;
    }
    return id;
}

void KeyTable::rehash(size_t slotCount) {
    slots_.assign(slotCount, 0);
    const size_t mask = slotCount - 1;
    for (size_t id = 0; id < size(); ++id) {
        size_t i = hashKey(key(static_cast<KeyId>(id))) & mask;
        while (slots_[i] != 0) i = (i + 1) & mask;
        slots_[i] = static_cast<KeyId>(id) + 1;
    }
}

std::shared_ptr<const KeyTable> keySubset(const std::shared_ptr<const KeyTable> &table, std::string_view prefix) {
    auto sub = std::make_shared<KeyTable>();
    sub->parent_ = table;
    if (!table) return sub;
    for (size_t id = 0; id < table->size(); ++id) {
        const std::string_view k = table->key(static_cast<KeyId>(id));
        if (k.compare(0, prefix.size(), prefix) != 0) continue;
        sub->add(k);
        sub->parentIds_.push_back(static_cast<KeyId>(id));
    }
    return sub;
}

// --- Snapshot -------------------------------------------------------------------------------

Snapshot::Snapshot() : keys_(), own_(std::make_shared<KeyTable>()) { keys_ = own_; }

void Snapshot::useKeys(std::shared_ptr<const KeyTable> keys) {
    if (!keys) keys = std::make_shared<KeyTable>();  // no table: no keys
    std::vector<SnapshotValue> vals(keys->size());
    std::vector<uint8_t> present(keys->size(), 0);
    if (keys_) {
        for (size_t i = 0; i < present_.size(); ++i) {
            if (!present_[i]) continue;
            const KeyId id = keys->find(keys_->key(static_cast<KeyId>(i)));
            if (id < 0) continue;
            vals[id] = vals_[i];
            present[id] = 1;
        }
    }
    keys_ = std::move(keys);
    own_.reset();
    vals_ = std::move(vals);
    present_ = std::move(present);
}

KeyId Snapshot::slotFor(std::string_view key) {
    if (key.empty()) return -1;  // a key that did not fit (KeyBuf)
    if (!own_) return keys_->find(key);
    const KeyId id = own_->add(key);
    if (static_cast<size_t>(id) >= present_.size()) {
        vals_.resize(own_->size());
        present_.resize(own_->size(), 0);
    }
    return id;
}

bool Snapshot::setIfChanged(KeyId id, const SnapshotValue &val) {
    if (id < 0 || static_cast<size_t>(id) >= present_.size()) return false;
    if (present_[id] && vals_[id] == val) return false;
    vals_[id] = val;
    present_[id] = 1;
    return true;
}

void Snapshot::clear() { std::fill(present_.begin(), present_.end(), 0); }

void Snapshot::erasePrefix(std::string_view prefix) {
    for (size_t i = 0; i < present_.size(); ++i) {
        if (present_[i] && keys_->key(static_cast<KeyId>(i)).compare(0, prefix.size(), prefix) == 0) present_[i] = 0;
    }
}

KeyId Snapshot::mapId(const Snapshot &other, KeyId id) const {
    if (other.keys_ == keys_) return id;
    if (other.keys_->parent() == keys_.get()) return other.keys_->parentId(id);
    return keys_->find(other.keys_->key(id));
}

void Snapshot::mergeFrom(const Snapshot &other) {
    for (size_t i = 0; i < other.present_.size(); ++i) {
        if (!other.present_[i]) continue;
        const KeyId id = static_cast<KeyId>(i);
        setIfChanged(own_ ? slotFor(other.keys_->key(id)) : mapId(other, id), other.vals_[i]);
    }
}

void Snapshot::eraseKeysOf(const Snapshot &other) {
    for (size_t i = 0; i < other.present_.size(); ++i) {
        if (other.present_[i]) erase(mapId(other, static_cast<KeyId>(i)));
    }
}

}  // namespace yad
