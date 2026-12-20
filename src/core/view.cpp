#include "yad/view.hpp"
#include "cards_internal.hpp"
#include "yad/assets.hpp"
#include "yad/text_buf.hpp"

#include <algorithm>
#include <cmath>

namespace yad {

namespace {

int resolvePixels(const SizeSpec &spec, int availableTotal) {
    switch (spec.mode) {
        case SizeSpec::Mode::FixedPx: return std::max(1, static_cast<int>(std::llround(spec.value)));
        case SizeSpec::Mode::Percent: return std::max(1, static_cast<int>(std::llround((availableTotal * spec.value) / 100.0)));
        case SizeSpec::Mode::Stretch:
        default: return 0;
    }
}

// The sizes of n rows or columns (spec(i) gives each one's SizeSpec) into out[n].
template <typename SpecOf>
void distributeSizes(int n, SpecOf &&spec, int totalAvail, int gap, int *out) {
    for (int i = 0; i < n; ++i) out[i] = 0;
    const int usable = std::max(0, totalAvail - std::max(0, n - 1) * gap);

    int fixedUsed = 0;
    double stretchSum = 0.0;
    for (int i = 0; i < n; ++i) {
        if (spec(i).mode == SizeSpec::Mode::Stretch) stretchSum += std::max(1.0, spec(i).value);
        else {
            out[i] = resolvePixels(spec(i), usable);
            fixedUsed += out[i];
        }
    }
    if (stretchSum > 0.0) {
        const int rem = std::max(0, usable - fixedUsed);
        int assigned = 0;
        int lastIdx = -1;
        for (int i = 0; i < n; ++i) {
            if (spec(i).mode == SizeSpec::Mode::Stretch) {
                lastIdx = i;
                const int px = static_cast<int>(std::floor((rem * std::max(1.0, spec(i).value)) / stretchSum));
                out[i] = px;
                assigned += px;
            }
        }
        if (lastIdx >= 0 && assigned < rem) out[lastIdx] += (rem - assigned);
    }
}

}  // namespace

DashboardView::DashboardView(int width, int height, PixelFormat format, int stripHeight, PixelAllocator alloc)
    : ownedFb_(std::in_place, width, height, format, stripHeight, alloc), fb_(*ownedFb_) {}
DashboardView::DashboardView(Framebuffer &externalFb) : fb_(externalFb) {}
DashboardView::~DashboardView() = default;

void DashboardView::setStripHeight(int stripHeight) { fb_.setStripCapacity(stripHeight); }
void DashboardView::setPixelFormat(PixelFormat format) { fb_.setFormat(format); }

void DashboardView::resize(int width, int height) {
    if (width != fb_.width() || height != fb_.height()) {
        fb_.resize(width, height);
        prepareConfig(false);  // the layout changed: so did what each page needs
        rebuildPage();
    }
}

void DashboardView::setConfig(const DashboardConfig &config) {
    ownedConfig_ = config;
    activeConfig_ = &ownedConfig_;
    if (currentPage_ >= static_cast<int>(this->config().pages.size())) currentPage_ = 0;
    prepareConfig(true);
    rebuildPage();
}

void DashboardView::setConfigRef(const DashboardConfig *config) {
    ownedConfig_ = DashboardConfig{};
    activeConfig_ = config ? config : &ownedConfig_;
    if (currentPage_ >= static_cast<int>(this->config().pages.size())) currentPage_ = 0;
    prepareConfig(true);
    rebuildPage();
}

void DashboardView::setPage(int index) {
    const auto &cfg = config();
    if (cfg.pages.empty()) return;
    const int n = static_cast<int>(cfg.pages.size());
    const int wrapped = ((index % n) + n) % n;
    if (wrapped != currentPage_) {
        currentPage_ = wrapped;
        rebuildPage();
    }
}

void DashboardView::nextPage() { setPage(currentPage_ + 1); }
void DashboardView::prevPage() { setPage(currentPage_ - 1); }

bool DashboardView::hasPageSwitcher() const {
    for (const CardState *st : cards()) {
        if (st->kind == CardState::Kind::PageSwitcher) return true;
    }
    return false;
}

DashboardView::TapResult DashboardView::hitTest(int x, int y) const {
    const size_t n = config().pages.size();
    for (const CardState *st : cards()) {
        if (st->kind != CardState::Kind::PageSwitcher || !st->col) continue;
        const TapResult hit = hitTestPageSwitcherCard(*st, n, x, y);
        if (hit.kind != TapResult::Kind::None) return hit;
    }
    for (const CardState *st : cards()) {
        if (st->kind != CardState::Kind::PipeWireErrors || !st->col) continue;
        const TapResult hit = hitTestPipeWireCard(*st, x, y);
        if (hit.kind != TapResult::Kind::None) return hit;
    }
    for (const CardState *st : cards()) {
        if (!st->col) continue;
        const Rect &r = st->frameRect;
        if (x < r.x || x > r.right() || y < r.y || y > r.bottom()) continue;
        const std::string_view act = st->col->cardParams.getText("tap_action");
        if (!act.empty()) return {TapResult::Kind::Action, -1, act, {}, {}};
        break;
    }
    return {};
}

void DashboardView::prepareConfig(bool collectKeys) {
    // Build every page once, with the arena measuring (no block: every piece comes from the heap
    // and is counted), and keep the biggest; with collectKeys, also collect the keys cards read.
    std::shared_ptr<KeyTable> table = collectKeys ? std::make_shared<KeyTable>() : nullptr;
    arena_.release();
    size_t biggest = 0;
    for (size_t pi = 0; pi < config().pages.size(); ++pi) {
        buildPage(static_cast<int>(pi), table.get());
        biggest = std::max(biggest, arena_.spilled());
        arena_.reset();
    }
    cards_ = nullptr;
    cardCount_ = 0;
    if (table) keys_ = std::move(table);
    arenaBytes_ = biggest;
    arena_.reserve(arenaBytes_);
}

void DashboardView::rebuildPage() {
    cards_ = nullptr;
    cardCount_ = 0;
    arena_.reset();
    if (config().pages.empty()) return;
    buildPage(currentPage_, nullptr);
}

void DashboardView::buildPage(int pageIndex, KeyTable *collect) {
    const auto &cfg = config();
    const KeyResolver keys{collect, collect ? nullptr : keys_.get()};
    const CardBuildCtx buildCtx{cfg, fb_, pageIndex, keys, arena_};
    const PageConfig &page = cfg.pages[pageIndex];
    const int margin = page.fullscreen ? 0 : cfg.theme.outerMargin;
    const int rowGap = page.fullscreen ? 0 : cfg.theme.rowGap;
    const int rootW = std::max(1, fb_.width() - 2 * margin);
    const int rootH = std::max(1, fb_.height() - 2 * margin);

    // Row heights and column widths are needed only here: on the stack (the arena for a page
    // with more rows or columns than fit there).
    const int rowCount = static_cast<int>(page.rows.size());
    size_t total = 0, maxCols = 0;
    for (const auto &row : page.rows) {
        total += row.columns.size();
        maxCols = std::max(maxCols, row.columns.size());
    }
    constexpr size_t kStackSizes = 16;
    int rowStack[kStackSizes], colStack[kStackSizes];
    int *rowHeights = page.rows.size() <= kStackSizes ? rowStack : arena_.array<int>(page.rows.size());
    int *colWidths = maxCols <= kStackSizes ? colStack : arena_.array<int>(maxCols);
    distributeSizes(rowCount, [&](int i) -> const SizeSpec & { return page.rows[i].height; }, rootH, rowGap, rowHeights);
    cards_ = arena_.array<CardState *>(total);
    cardCount_ = 0;

    int curY = margin;
    for (size_t ri = 0; ri < page.rows.size(); ++ri) {
        const RowConfig &row = page.rows[ri];
        const int rowH = rowHeights[ri];

        distributeSizes(static_cast<int>(row.columns.size()),
                        [&](int i) -> const SizeSpec & { return row.columns[i].width; }, rootW, row.gap, colWidths);

        int curX = margin;
        for (size_t ci = 0; ci < row.columns.size(); ++ci) {
            const ColumnConfig &col = row.columns[ci];
            const int cellW = colWidths[ci];

            CardState *st = makeCard(col.cardType, arena_);
            st->col = &col;
            st->cellRect = {curX, curY, cellW, rowH};
            st->background = col.background;

            const std::string_view npName = col.ninePatch.empty() ? std::string_view(cfg.theme.defaultNinePatch) : col.ninePatch;
            if (!npName.empty() && !equalsNoCase(npName, "none")) {
                st->ninePatch = findNinePatchAsset(npName);
            }

            int fw = cellW, fh = rowH;
            if (col.cardWidth.value > 0) fw = std::min(cellW, resolvePixels(col.cardWidth, rootW));
            if (col.cardHeight.value > 0) fh = std::min(rowH, resolvePixels(col.cardHeight, rootH));
            int fx = curX, fy = curY;
            if ((col.cardWidth.value > 0 || col.cardHeight.value > 0) && col.hasAlignment) {
                if (col.alignment & AlignRight) fx = curX + (cellW - fw);
                else if (col.alignment & AlignHCenter) fx = curX + (cellW - fw) / 2;
                if (col.alignment & AlignBottom) fy = curY + (rowH - fh);
                else if (col.alignment & AlignVCenter) fy = curY + (rowH - fh) / 2;
            }
            st->frameRect = {fx, fy, fw, fh};

            Margins m = col.padding;
            if (st->ninePatch) m = st->ninePatch->contentMargins + m;
            st->contentRect = {
                fx + m.left,
                fy + m.top,
                std::max(0, fw - m.left - m.right),
                std::max(0, fh - m.top - m.bottom)
            };

            cardOps(st->kind).build(*st, buildCtx);
            cards_[cardCount_++] = st;
            curX += cellW + row.gap;
        }
        curY += rowH + rowGap;
    }
}

void DashboardView::prepareFrame(const Snapshot &snapshot, uint64_t nowMs, std::time_t nowWallSec) {
    if (nowWallSec == 0) nowWallSec = std::time(nullptr);
    localtime_r(&nowWallSec, &frameTm_);

    const KeyReader rd{snapshot, keys_.get(), snapshot.keyTable() == keys_.get()};
    const CardPrepareCtx ctx{config().theme, rd, frameTm_, nowMs, pipeWire_};

    for (CardState *stPtr : cards()) {
        CardState &st = *stPtr;
        if (st.contentRect.empty() || !st.col || st.kind == CardState::Kind::Spacer) continue;
        cardOps(st.kind).prepare(st, ctx);
    }
}

void DashboardView::renderStrip(const Snapshot &snapshot, int y, int lineCount) {
    (void)snapshot;
    fb_.setStripWindow(y, lineCount);
    if (fb_.stripHeight() <= 0) return;

    const auto &cfg = config();
    fb_.clear(cfg.theme.background);

    const int stripY0 = fb_.stripY();
    const int stripY1 = stripY0 + fb_.stripHeight();
    const CardRenderCtx ctx{cfg, fb_, currentPage_, stripY0, stripY1};

    for (CardState *stPtr : cards()) {
        const CardState &st = *stPtr;
        if (!st.col) continue;
        const Rect &fr = st.frameRect;
        const Rect &r = st.contentRect;
        const int cardY0 = std::min(fr.y, r.y);
        const int cardY1 = std::max(fr.y + fr.h, r.y + r.h);
        if (cardY0 >= stripY1 || cardY1 <= stripY0) continue;

        fb_.setClip(fr);
        if (st.background.valid) fb_.fillRect(fr, st.background);
        if (st.ninePatch) fb_.drawNinePatch(fr, *st.ninePatch);
        if (r.empty() || st.kind == CardState::Kind::Spacer) continue;

        fb_.setClip(r);
        if (fb_.clip().empty()) continue;

        cardOps(st.kind).render(st, ctx);
    }

    fb_.resetClip();
}

void DashboardView::render(const Snapshot &snapshot, uint64_t nowMs, std::time_t nowWallSec) {
    prepareFrame(snapshot, nowMs, nowWallSec);
    renderStrip(snapshot, 0, fb_.bufferHeight());
}

}  // namespace yad
