#pragma once

#include "yad/arena.hpp"
#include "yad/assets.hpp"
#include "yad/config.hpp"
#include "yad/fb.hpp"
#include "yad/platform.hpp"
#include "yad/types.hpp"
#include "yad/view.hpp"

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string_view>

namespace yad {

// A card's snapshot key ids: added to the table while a config's keys are collected, looked up
// when a page is built. An empty name is no key.
struct KeyResolver {
    KeyTable *build = nullptr;
    const KeyTable *lookup = nullptr;
    KeyId operator()(std::string_view name) const {
        if (name.empty()) return -1;
        if (build) return build->add(name);
        return lookup ? lookup->find(name) : -1;
    }
};

// Reads cards' keys from a snapshot: by id when it uses the view's key table, else by name.
struct KeyReader {
    const Snapshot &snapshot;
    const KeyTable *keys;
    bool sameTable;

    const SnapshotValue *find(KeyId id) const {
        if (id < 0 || !keys) return nullptr;
        return sameTable ? snapshot.find(id) : snapshot.find(keys->key(id));
    }
    bool has(KeyId id) const { return find(id) != nullptr; }
    double num(KeyId id, double fallback = 0.0, bool *ok = nullptr) const {
        if (const SnapshotValue *v = find(id)) return v->asDouble(fallback, ok);
        if (ok) *ok = false;
        return fallback;
    }
    bool flag(KeyId id, bool fallback = false) const {
        const SnapshotValue *v = find(id);
        return v ? v->asBool(fallback) : fallback;
    }
};

// Card state: the common part, and one struct per kind (in cards.cpp) with what that kind
// resolved at build time and what it keeps between frames.
struct CardState {
    enum class Kind : uint8_t {
        Spacer,
        Clock,
        Weather,
        BtopBar,
        NetActivity,
        SensorDot,
        HaSensor,
        Placeholder,
        PageSwitcher,
        PipeWireErrors,
        Button,
        HostPie,
        Count
    };

    // Cards live in the view's arena, which runs no destructors: every card type is trivially
    // destructible (views, ids, fixed buffers, arena-backed arrays).
    explicit CardState(Kind k) : kind(k) {}

    Kind kind;
    Rect cellRect;
    Rect frameRect;
    Rect contentRect;
    const NinePatchAsset *ninePatch = nullptr;
    Color background = Color::invalid();
    const ColumnConfig *col = nullptr;
};

struct CardBuildCtx {
    const DashboardConfig &cfg;
    const Framebuffer &fb;
    int currentPage;
    const KeyResolver &keys;
    Arena &arena;
};

struct CardPrepareCtx {
    const ThemeConfig &theme;
    const KeyReader &rd;
    const std::tm &frameTm;
    uint64_t nowMs;
    IPipeWireProvider *pipeWire;
};

struct CardRenderCtx {
    const DashboardConfig &cfg;
    Framebuffer &fb;
    int currentPage;
    int stripY0;
    int stripY1;
};

struct CardOps {
    void (*build)(CardState &st, const CardBuildCtx &ctx);
    void (*prepare)(CardState &st, const CardPrepareCtx &ctx);
    void (*render)(const CardState &st, const CardRenderCtx &ctx);
};

CardState *makeCard(std::string_view type, Arena &arena);
const CardOps &cardOps(CardState::Kind kind);

DashboardView::TapResult hitTestPageSwitcherCard(const CardState &st, size_t pageCount, int x, int y);
DashboardView::TapResult hitTestPipeWireCard(const CardState &st, int x, int y);

}  // namespace yad
