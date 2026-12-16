#include "yad/view.hpp"
#include "yad/assets.hpp"
#include "yad/detail_format.hpp"
#include "yad/ha_values.hpp"
#include "yad/platform.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace yad {

namespace {

static std::string toLower(std::string_view sv) {
    std::string s(sv);
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static std::string trim(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

static std::string resolveMetricKey(const ParamMap &p, const std::string &rawKey) {
    if (rawKey.empty()) return {};
    std::string host = p.contains("node_exporter") ? p.getString("node_exporter") : p.getString("source_host");
    host = trim(host);
    if (host.empty() || toLower(host) == "local") {
        return rawKey;
    }
    const std::string prefix = host + ".";
    if (rawKey.compare(0, prefix.size(), prefix) == 0) {
        return rawKey;
    }
    return prefix + rawKey;
}

static inline Color lerpColor1024(Color a, Color b, int t1024) {
    t1024 = std::clamp(t1024, 0, 1024);
    return Color::rgba(
        static_cast<uint8_t>(a.r + ((b.r - a.r) * t1024 + 512) / 1024),
        static_cast<uint8_t>(a.g + ((b.g - a.g) * t1024 + 512) / 1024),
        static_cast<uint8_t>(a.b + ((b.b - a.b) * t1024 + 512) / 1024));
}

// Pure 32-bit integer thermal gradient (pct10 = pct * 10 in [0..1000]).
// Avoids software-emulated double FPU math on ESP32 / Cortex-M!
static Color btopThermalColor10(int pct10) {
    constexpr Color green  = {0x34, 0xc7, 0x59, 255, true};
    constexpr Color yellow = {0xf5, 0xc4, 0x51, 255, true};
    constexpr Color orange = {0xff, 0x95, 0x00, 255, true};
    constexpr Color red    = {0xff, 0x3b, 0x30, 255, true};
    pct10 = std::clamp(pct10, 0, 1000);
    if (pct10 < 500) return lerpColor1024(green, yellow, (pct10 * 1024) / 500);
    if (pct10 < 800) return lerpColor1024(yellow, orange, ((pct10 - 500) * 1024) / 300);
    return lerpColor1024(orange, red, ((pct10 - 800) * 1024) / 200);
}

// net/disk_activity intensity ramps, by permille of the card's scale. Download/read reuses the
// btop green->yellow->orange->red; upload/write runs blue->violet->magenta so the two halves stay
// distinguishable at every level.
static Color activityRxColor10(int pm) { return btopThermalColor10(pm); }
static Color activityTxColor10(int pm) {
    constexpr Color blue    = {0x00, 0xa5, 0xdb, 255, true};
    constexpr Color violet  = {0x8e, 0x5c, 0xf6, 255, true};
    constexpr Color magenta = {0xe8, 0x4f, 0xe0, 255, true};
    constexpr Color pink    = {0xff, 0x3b, 0x8e, 255, true};
    pm = std::clamp(pm, 0, 1000);
    if (pm < 500) return lerpColor1024(blue, violet, (pm * 1024) / 500);
    if (pm < 800) return lerpColor1024(violet, magenta, ((pm - 500) * 1024) / 300);
    return lerpColor1024(magenta, pink, ((pm - 800) * 1024) / 200);
}

// "%.*f" plus unit, without the "-0" printf gives for small negatives that round to zero (-0.3 -> "0°C").
static std::string formatFixed(double v, int precision, const std::string &unit) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.*f", std::clamp(precision, 0, 6), v);
    const char *num = buf;
    if (buf[0] == '-' && std::strspn(buf + 1, "0.") == std::strlen(buf + 1)) ++num;
    return std::string(num) + unit;
}

static std::string formatRate(double bps) {
    char buf[32];
    if (bps >= 1024.0 * 1024.0 * 1024.0) std::snprintf(buf, sizeof(buf), "%.1fG", bps / (1024.0 * 1024.0 * 1024.0));
    else if (bps >= 1024.0 * 1024.0) std::snprintf(buf, sizeof(buf), "%.1fM", bps / (1024.0 * 1024.0));
    else if (bps >= 1000.0) std::snprintf(buf, sizeof(buf), "%.0fK", std::max(1.0, bps / 1024.0));
    else std::snprintf(buf, sizeof(buf), "%dB", std::max(0, static_cast<int>(std::llround(bps))));
    return buf;
}

static std::vector<std::string> splitSpecItems(const std::string &spec) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= spec.size()) {
        const size_t sep = spec.find_first_of("+,", pos);
        const std::string item = trim(spec.substr(pos, sep == std::string::npos ? std::string::npos : sep - pos));
        if (!item.empty()) out.push_back(item);
        if (sep == std::string::npos) break;
        pos = sep + 1;
    }
    return out;
}

static std::string formatCapacityGiB(double usedGb, double totalGb) {
    char buf[32];
    if (totalGb >= 10240.0) std::snprintf(buf, sizeof(buf), "%.1f/%.0fT", usedGb / 1024.0, totalGb / 1024.0);
    else if (totalGb >= 1000.0) std::snprintf(buf, sizeof(buf), "%.1f/%.1fT", usedGb / 1024.0, totalGb / 1024.0);
    else if (totalGb >= 100.0) std::snprintf(buf, sizeof(buf), "%.0f/%.0fG", usedGb, totalGb);
    else if (totalGb >= 10.0) std::snprintf(buf, sizeof(buf), "%.1f/%.0fG", usedGb, totalGb);
    else std::snprintf(buf, sizeof(buf), "%.1f/%.1fG", usedGb, totalGb);
    return buf;
}

static std::string formatQtDateTime(const std::string &fmt, const std::tm &tmVal) {
    static const char *kDaysShort[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *kMonthsShort[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };

    std::string out;
    out.reserve(fmt.size() + 8);
    size_t i = 0;
    while (i < fmt.size()) {
        auto matchAt = [&](const char *tok) {
            const size_t len = std::strlen(tok);
            if (fmt.compare(i, len, tok) == 0) {
                i += len;
                return true;
            }
            return false;
        };
        char buf[16];
        if (matchAt("yyyy")) { std::snprintf(buf, sizeof(buf), "%04d", tmVal.tm_year + 1900); out += buf; }
        else if (matchAt("yy")) { std::snprintf(buf, sizeof(buf), "%02d", (tmVal.tm_year + 1900) % 100); out += buf; }
        else if (matchAt("MMM")) { out += kMonthsShort[std::clamp(tmVal.tm_mon, 0, 11)]; }
        else if (matchAt("MM")) { std::snprintf(buf, sizeof(buf), "%02d", tmVal.tm_mon + 1); out += buf; }
        else if (matchAt("ddd")) { out += kDaysShort[std::clamp(tmVal.tm_wday, 0, 6)]; }
        else if (matchAt("dd")) { std::snprintf(buf, sizeof(buf), "%02d", tmVal.tm_mday); out += buf; }
        else if (matchAt("HH")) { std::snprintf(buf, sizeof(buf), "%02d", tmVal.tm_hour); out += buf; }
        else if (matchAt("mm")) { std::snprintf(buf, sizeof(buf), "%02d", tmVal.tm_min); out += buf; }
        else if (matchAt("ss")) { std::snprintf(buf, sizeof(buf), "%02d", tmVal.tm_sec); out += buf; }
        else { out.push_back(fmt[i++]); }
    }
    return out;
}

struct WeatherVisual {
    const char *icon;
    Color tint;
};

static WeatherVisual weatherConditionVisual(WeatherCondition c, Color fallbackTint) {
    switch (c) {
        case WeatherCondition::Sunny: return {"weather_sunny", Color::rgba(0xf5, 0xc4, 0x51)};
        case WeatherCondition::ClearNight: return {"weather_night", Color::rgba(0xa8, 0xc7, 0xfa)};
        case WeatherCondition::PartlyCloudy: return {"weather_partlycloudy", Color::rgba(0xf5, 0xc4, 0x51)};
        case WeatherCondition::Cloudy: return {"weather_cloudy", Color::rgba(0x9f, 0xb3, 0xc8)};
        case WeatherCondition::Rainy:
        case WeatherCondition::Pouring: return {"weather_rainy", Color::rgba(0x00, 0xa5, 0xdb)};
        case WeatherCondition::Lightning:
        case WeatherCondition::LightningRainy: return {"weather_lightning", Color::rgba(0xff, 0xd1, 0x66)};
        case WeatherCondition::Snowy:
        case WeatherCondition::SnowyRainy:
        case WeatherCondition::Hail: return {"weather_snowy", Color::rgba(0xdc, 0xee, 0xff)};
        case WeatherCondition::Fog: return {"weather_fog", Color::rgba(0x9f, 0xb3, 0xc8)};
        case WeatherCondition::Windy:
        case WeatherCondition::WindyVariant: return {"weather_windy", Color::rgba(0x64, 0xd2, 0xff)};
        case WeatherCondition::Exceptional:
        case WeatherCondition::None: break;
    }
    return {"weather", fallbackTint};
}

static WeatherCondition conditionOf(const Snapshot &snapshot, const std::string &entityKey) {
    return static_cast<WeatherCondition>(static_cast<int>(snapshot.getDouble(entityKey + ".condition", 0.0)));
}

static bool isFahrenheit(const Snapshot &snapshot, const std::string &unitKey) {
    static const int kF = haUnitCode("\xC2\xB0" "F");
    return static_cast<int>(snapshot.getDouble(unitKey, 0.0)) == kF;
}

static int resolvePixels(const SizeSpec &spec, int availableTotal) {
    switch (spec.mode) {
        case SizeSpec::Mode::FixedPx: return std::max(1, static_cast<int>(std::llround(spec.value)));
        case SizeSpec::Mode::Percent: return std::max(1, static_cast<int>(std::llround((availableTotal * spec.value) / 100.0)));
        case SizeSpec::Mode::Stretch:
        default: return 0;
    }
}

static std::vector<int> distributeSizes(const std::vector<SizeSpec> &specs, int totalAvail, int gap) {
    const int n = static_cast<int>(specs.size());
    std::vector<int> out(n, 0);
    const int usable = std::max(0, totalAvail - std::max(0, n - 1) * gap);

    int fixedUsed = 0;
    double stretchSum = 0.0;
    for (int i = 0; i < n; ++i) {
        if (specs[i].mode == SizeSpec::Mode::Stretch) stretchSum += std::max(1.0, specs[i].value);
        else {
            out[i] = resolvePixels(specs[i], usable);
            fixedUsed += out[i];
        }
    }
    if (stretchSum > 0.0) {
        const int rem = std::max(0, usable - fixedUsed);
        int assigned = 0;
        int lastIdx = -1;
        for (int i = 0; i < n; ++i) {
            if (specs[i].mode == SizeSpec::Mode::Stretch) {
                lastIdx = i;
                const int px = static_cast<int>(std::floor((rem * std::max(1.0, specs[i].value)) / stretchSum));
                out[i] = px;
                assigned += px;
            }
        }
        if (lastIdx >= 0 && assigned < rem) out[lastIdx] += (rem - assigned);
    }
    return out;
}

static void drawIconTextRow(Framebuffer &fb,
                            const Rect &r,
                            const IconAsset *icon,
                            Color iconTint,
                            const BitmapFont *font,
                            const std::string &text,
                            Color textColor,
                            int spacing) {
    if (!font || r.empty()) return;
    const int textW = fb.measureText(*font, text);
    const int iconW = icon ? (icon->size + spacing) : 0;
    const int totalW = iconW + textW;
    int x = r.x;
    if (totalW < r.w) x += (r.w - totalW) / 2;
    if (icon) {
        const int iy = r.y + (r.h - icon->size) / 2;
        fb.drawIcon(x, iy, *icon, iconTint);
        x += icon->size + spacing;
    }
    const Rect textRect{x, r.y, std::max(0, r.x + r.w - x), r.h};
    fb.setClip(textRect);
    fb.drawText(textRect, *font, text, textColor, AlignLeft | AlignVCenter);
}

static bool consumeMetricSample(const Snapshot &snapshot,
                                const ParamMap &p,
                                const std::string &presenceKey,
                                bool &hasSeq,
                                double &lastSeq) {
    const std::string seqKey = resolveMetricKey(p, "_seq");
    if (snapshot.contains(seqKey)) {
        const double seq = snapshot.getDouble(seqKey, -1.0);
        if (hasSeq && seq == lastSeq) return false;
        lastSeq = seq;
        hasSeq = true;
        return true;
    }
    return presenceKey.empty() || snapshot.contains(presenceKey);
}

static std::vector<Rect> computePageTabRects(const Rect &r, int count, int gap) {
    std::vector<Rect> rects;
    if (count <= 0 || r.empty()) return rects;
    const int totalGap = std::max(0, count - 1) * gap;
    const int usable = std::max(count, r.w - totalGap);
    const int baseW = usable / count;
    const int rem = usable % count;
    int x = r.x;
    rects.reserve(count);
    for (int i = 0; i < count; ++i) {
        const int w = baseW + (i < rem ? 1 : 0);
        rects.push_back({x, r.y, w, r.h});
        x += w + gap;
    }
    return rects;
}

// A page switcher's "links": extra tabs after the pages, as "label=action" items separated by
// commas (e.g. "photos=app:photos"). The action runs as a tap action.
struct SwitcherLink {
    std::string label;
    std::string action;
};

std::vector<SwitcherLink> parseSwitcherLinks(const ParamMap &p) {
    std::vector<SwitcherLink> out;
    for (const std::string &item : splitSpecItems(p.getString("links"))) {
        const size_t eq = item.find('=');
        if (eq == std::string::npos) continue;
        SwitcherLink link{trim(item.substr(0, eq)), trim(item.substr(eq + 1))};
        if (!link.action.empty()) out.push_back(std::move(link));
    }
    return out;
}

}  // namespace

struct DashboardView::CardState {
    enum class Kind {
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
        Button
    };

    Kind kind = Kind::Spacer;
    Rect cellRect;
    Rect frameRect;
    Rect contentRect;
    const NinePatchAsset *ninePatch = nullptr;
    Color background = Color::invalid();
    const ColumnConfig *col = nullptr;

    std::vector<uint16_t> history;  // stored in permille [0..1000]
    std::vector<float> rxHist;      // net_activity: raw bytes/s per poll
    std::vector<float> txHist;
    double autoPeakBps = 128.0 * 1024.0;
    double scaleMaxBps = 125e6;     // net/disk_activity: top of the linear/log graph scale
    bool diskMode = false;          // disk_activity: read/write instead of rx/tx
    double barsScaleMaxBps = 128.0 * 1024.0;  // "bars" style: fixed max or decaying auto peak
    double lastSeq = -1.0;
    bool hasSeq = false;
    int scrollOffset = 0;
    int scrollDir = 1;
    uint64_t lastThrottleMs = 0;
    bool hasThrottle = false;
    std::string cachedText;
    std::string cachedSubText;
    std::string cachedExtraText;
    std::string cachedIcon = "weather";
    Color cachedTint = Color::invalid();
    int cachedPct10 = 0;       // [0..1000]
    int cachedRxPermille = 0;  // [0..1000]
    int cachedTxPermille = 0;  // [0..1000]
    bool cachedBool = false;
    PipeWireErrorCounts cachedPw;
    std::vector<SwitcherLink> links;  // page_switcher: extra "links" tabs after the pages
};

DashboardView::DashboardView(int width, int height, PixelFormat format, int stripHeight)
    : fb_(width, height, format, stripHeight) {}
DashboardView::~DashboardView() = default;

void DashboardView::setStripHeight(int stripHeight) { fb_.setStripCapacity(stripHeight); }
void DashboardView::setPixelFormat(PixelFormat format) { fb_.setFormat(format); }

void DashboardView::resize(int width, int height) {
    if (width != fb_.width() || height != fb_.height()) {
        fb_.resize(width, height);
        rebuildPage();
    }
}

void DashboardView::setConfig(const DashboardConfig &config) {
    ownedConfig_ = config;
    activeConfig_ = &ownedConfig_;
    if (currentPage_ >= static_cast<int>(this->config().pages.size())) currentPage_ = 0;
    rebuildPage();
}

void DashboardView::setConfigRef(const DashboardConfig *config) {
    ownedConfig_ = DashboardConfig{};
    activeConfig_ = config ? config : &ownedConfig_;
    if (currentPage_ >= static_cast<int>(this->config().pages.size())) currentPage_ = 0;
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
    for (const auto &st : cards_) {
        if (st->kind == CardState::Kind::PageSwitcher) return true;
    }
    return false;
}

int DashboardView::hitTestPageSwitcher(int x, int y) const {
    const int n = static_cast<int>(config().pages.size());
    if (n <= 0) return -1;
    for (const auto &st : cards_) {
        if (st->kind != CardState::Kind::PageSwitcher || !st->col) continue;
        const Rect &r = st->contentRect;
        if (x < r.x || x > r.right() || y < r.y || y > r.bottom()) continue;
        const int gap = std::max(0, st->col->cardParams.getInt("gap", 4));
        const auto tabs = computePageTabRects(r, n + static_cast<int>(st->links.size()), gap);
        for (int i = 0; i < n; ++i) {
            if (x >= tabs[i].x && x <= tabs[i].right()) return i;
        }
    }
    return -1;
}

std::string DashboardView::hitTestPageSwitcherLink(int x, int y) const {
    const int n = static_cast<int>(config().pages.size());
    for (const auto &st : cards_) {
        if (st->kind != CardState::Kind::PageSwitcher || !st->col) continue;
        const Rect &r = st->contentRect;
        if (x < r.x || x > r.right() || y < r.y || y > r.bottom()) continue;
        const int gap = std::max(0, st->col->cardParams.getInt("gap", 4));
        const auto tabs = computePageTabRects(r, n + static_cast<int>(st->links.size()), gap);
        for (size_t i = 0; i < st->links.size(); ++i) {
            const Rect &tr = tabs[static_cast<size_t>(n) + i];
            if (x >= tr.x && x <= tr.right()) return st->links[i].action;
        }
    }
    return {};
}

void DashboardView::release() {
    released_ = true;
    cards_.clear();
    cards_.shrink_to_fit();
    fb_.release();
}

void DashboardView::restore() {
    if (!released_) return;
    released_ = false;
    fb_.resize(fb_.width(), fb_.height());
    rebuildPage();
}

std::string DashboardView::hitTestTapAction(int x, int y) const {
    for (const auto &st : cards_) {
        if (!st->col) continue;
        const Rect &r = st->frameRect;
        if (x < r.x || x > r.right() || y < r.y || y > r.bottom()) continue;
        return st->col->cardParams.getString("tap_action");
    }
    return {};
}

bool DashboardView::hitTestPipeWireErrors(int x, int y, std::string &outMatch, std::string &inMatch) const {
    for (const auto &st : cards_) {
        if (st->kind != CardState::Kind::PipeWireErrors || !st->col) continue;
        const Rect &r = st->frameRect;
        if (x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom()) {
            outMatch = st->col->cardParams.getString("out_match", "alsa_output.");
            inMatch = st->col->cardParams.getString("in_match", "alsa_input.");
            return true;
        }
    }
    return false;
}

void DashboardView::rebuildPage() {
    cards_.clear();
    if (released_) return;
    const auto &cfg = config();
    if (cfg.pages.empty()) return;

    const PageConfig &page = cfg.pages[currentPage_];
    const int margin = page.fullscreen ? 0 : cfg.theme.outerMargin;
    const int rowGap = page.fullscreen ? 0 : cfg.theme.rowGap;
    const int rootW = std::max(1, fb_.width() - 2 * margin);
    const int rootH = std::max(1, fb_.height() - 2 * margin);

    std::vector<SizeSpec> rowSpecs;
    rowSpecs.reserve(page.rows.size());
    for (const auto &row : page.rows) rowSpecs.push_back(row.height);
    const auto rowHeights = distributeSizes(rowSpecs, rootH, rowGap);

    int curY = margin;
    for (size_t ri = 0; ri < page.rows.size(); ++ri) {
        const RowConfig &row = page.rows[ri];
        const int rowH = rowHeights[ri];

        std::vector<SizeSpec> colSpecs;
        colSpecs.reserve(row.columns.size());
        for (const auto &col : row.columns) colSpecs.push_back(col.width);
        const auto colWidths = distributeSizes(colSpecs, rootW, row.gap);

        int curX = margin;
        for (size_t ci = 0; ci < row.columns.size(); ++ci) {
            const ColumnConfig &col = row.columns[ci];
            const int cellW = colWidths[ci];

            auto st = std::make_unique<CardState>();
            st->col = &col;
            st->cellRect = {curX, curY, cellW, rowH};
            st->background = col.background;

            std::string npName = col.ninePatch.empty() ? cfg.theme.defaultNinePatch : std::string(col.ninePatch);
            if (!npName.empty() && toLower(npName) != "none") {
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

            const std::string t = toLower(col.cardType);
            if (t == "clock") st->kind = CardState::Kind::Clock;
            else if (t == "weather") st->kind = CardState::Kind::Weather;
            else if (t == "btop_bar") st->kind = CardState::Kind::BtopBar;
            else if (t == "net_activity") st->kind = CardState::Kind::NetActivity;
            else if (t == "disk_activity") {
                st->kind = CardState::Kind::NetActivity;
                st->diskMode = true;
            }
            else if (t == "ha_binary" || t == "sensor_dot") st->kind = CardState::Kind::SensorDot;
            else if (t == "ha_sensor") st->kind = CardState::Kind::HaSensor;
            else if (t == "page_switcher" || t == "page_bar") {
                st->kind = CardState::Kind::PageSwitcher;
                st->links = parseSwitcherLinks(col.cardParams);
            }
            else if (t == "spacer") st->kind = CardState::Kind::Spacer;
            else if (t == "pipewire_errors") st->kind = CardState::Kind::PipeWireErrors;
            else if (t == "button") st->kind = CardState::Kind::Button;
            else st->kind = CardState::Kind::Placeholder;

            cards_.push_back(std::move(st));
            curX += cellW + row.gap;
        }
        curY += rowH + rowGap;
    }
}

void DashboardView::prepareFrame(const Snapshot &snapshot, uint64_t nowMs, std::time_t nowWallSec) {
    if (nowWallSec == 0) nowWallSec = std::time(nullptr);
    localtime_r(&nowWallSec, &frameTm_);

    const ThemeConfig &theme = config().theme;

    for (auto &stPtr : cards_) {
        CardState &st = *stPtr;
        const Rect &r = st.contentRect;
        if (r.empty() || !st.col || st.kind == CardState::Kind::Spacer) continue;

        const ParamMap &p = st.col->cardParams;

        switch (st.kind) {
            case CardState::Kind::Clock: {
                const std::string timeFmt = p.contains("time_format") ? p.getString("time_format") : "HH:mm:ss";
                const std::string dateFmt = p.contains("date_format") ? p.getString("date_format") : "ddd dd MMM";
                st.cachedText = !timeFmt.empty() ? formatQtDateTime(timeFmt, frameTm_) : std::string{};
                st.cachedSubText = !dateFmt.empty() ? formatQtDateTime(dateFmt, frameTm_) : std::string{};
                break;
            }

            case CardState::Kind::Weather: {
                const std::string entity = p.getString("entity", "weather.home");
                const std::string condEntity = p.getString("condition_entity");
                const std::string unit = p.getString("unit", "°C");
                const int precision = p.getInt("precision", 1);
                const uint64_t minUpdateMs = static_cast<uint64_t>(std::max(0, p.getInt("min_update_ms", 10000)));

                if (!st.hasThrottle || minUpdateMs == 0 || (nowMs - st.lastThrottleMs) >= minUpdateMs) {
                    std::string text = "--" + unit;
                    WeatherCondition cond = WeatherCondition::None;
                    const std::string stateKey = "ha." + entity;
                    const std::string tempAttrKey = stateKey + ".temperature";

                    bool hasEntityData = false;
                    if (snapshot.contains(tempAttrKey)) {
                        hasEntityData = true;
                        bool ok = false;
                        double temp = snapshot.getDouble(tempAttrKey, 0.0, &ok);
                        if (ok) {
                            if (isFahrenheit(snapshot, stateKey + ".temperature_unit") && unit == "°C") {
                                temp = (temp - 32.0) * 5.0 / 9.0;
                            }
                            text = formatFixed(temp, precision, unit);
                        }
                        cond = conditionOf(snapshot, stateKey);
                    } else if (snapshot.contains(stateKey)) {
                        hasEntityData = true;
                        bool ok = false;
                        double val = snapshot.getDouble(stateKey, 0.0, &ok);
                        if (ok) {
                            if (isFahrenheit(snapshot, stateKey + ".unit_of_measurement") && unit == "°C") {
                                val = (val - 32.0) * 5.0 / 9.0;
                            }
                            text = formatFixed(val, precision, unit);
                        }
                    }
                    if (!condEntity.empty()) cond = conditionOf(snapshot, "ha." + condEntity);
                    const WeatherVisual vis = weatherConditionVisual(cond, theme.accent);
                    st.cachedText = text;
                    st.cachedIcon = vis.icon;
                    st.cachedTint = vis.tint;
                    if (hasEntityData) {
                        st.lastThrottleMs = nowMs;
                        st.hasThrottle = true;
                    }
                }
                break;
            }

            case CardState::Kind::BtopBar: {
                if (r.w < 16 || r.h < 14) break;
                const std::string rawSource = p.getString("source");
                const std::string source = resolveMetricKey(p, rawSource);
                const std::string detailSource = resolveMetricKey(p, p.getString("detail_source"));
                const std::string unit = p.getString("unit", "%");
                const double maxVal = std::max(0.001, p.getDouble("max_value", 100.0));

                // Multi-disk space sum: "disk.<a+b>.used_pct" sums used_gb and total_gb across items.
                double raw = 0.0;
                std::string synthDetail;
                std::string presenceKey = source;
                if (rawSource.rfind("disk.", 0) == 0 && rawSource.find_first_of("+,") != std::string::npos) {
                    const size_t lastDot = rawSource.find_last_of('.');
                    if (lastDot != std::string::npos && lastDot > 5) {
                        const auto items = splitSpecItems(rawSource.substr(5, lastDot - 5));
                        double sumUsedGb = 0.0, sumTotalGb = 0.0;
                        std::vector<double> seenDevs;
                        for (const auto &it : items) {
                            const std::string dp = resolveMetricKey(p, "disk." + it + ".");
                            if (presenceKey == source) presenceKey = dp + "used_pct";
                            const double dev = snapshot.getDouble(dp + "dev_id", -1.0);
                            if (dev >= 0.0) {
                                if (std::find(seenDevs.begin(), seenDevs.end(), dev) != seenDevs.end()) continue;
                                seenDevs.push_back(dev);
                            }
                            sumUsedGb += snapshot.getDouble(dp + "used_gb", 0.0);
                            sumTotalGb += snapshot.getDouble(dp + "total_gb", 0.0);
                        }
                        if (sumTotalGb > 0.0) {
                            raw = (100.0 * sumUsedGb) / sumTotalGb;
                            synthDetail = formatCapacityGiB(sumUsedGb, sumTotalGb);
                        }
                    }
                } else {
                    raw = snapshot.getDouble(source, 0.0);
                }

                // No value at all (provider not up yet, or its data was dropped as stale): show "--"
                // and an empty graph rather than a plausible-looking 0%.
                if (!presenceKey.empty() && !snapshot.contains(presenceKey) && synthDetail.empty()) {
                    st.cachedPct10 = 0;
                    st.cachedText = "--";
                    st.history.clear();
                    st.hasSeq = false;
                    break;
                }

                const double pct = std::clamp((raw / maxVal) * 100.0, 0.0, 100.0);
                const int pct10 = std::clamp(static_cast<int>(pct * 10.0 + 0.5), 0, 1000);
                st.cachedPct10 = pct10;
                char detailBuf[48];
                if (!detailSource.empty() && formatDetail(snapshot, detailSource, detailBuf, sizeof(detailBuf))) {
                    st.cachedText = detailBuf;
                } else if (const SnapshotValue *dv = detailSource.empty() ? nullptr : snapshot.find(detailSource)) {
                    // Any other key: its value as is.
                    if (dv->type == SnapshotValue::Type::Double) std::snprintf(detailBuf, sizeof(detailBuf), "%.6g", dv->dVal);
                    else if (dv->type == SnapshotValue::Type::Bool) std::snprintf(detailBuf, sizeof(detailBuf), "%s", dv->bVal ? "true" : "false");
                    else detailBuf[0] = '\0';
                    st.cachedText = detailBuf;
                } else if (!synthDetail.empty()) {
                    st.cachedText = synthDetail;
                } else if (unit == "%") {
                    st.cachedText = std::to_string((pct10 + 5) / 10) + "%";
                } else {
                    st.cachedText = formatFixed(raw, 1, unit);
                }
                if (consumeMetricSample(snapshot, p, presenceKey, st.hasSeq, st.lastSeq)) {
                    st.history.push_back(static_cast<uint16_t>(pct10));
                    if (st.history.size() > 64) st.history.erase(st.history.begin());
                }
                break;
            }

            case CardState::Kind::NetActivity: {
                if (r.w < 40 || r.h < 22) break;
                // disk_activity reuses this card: read plays rx, write plays tx.
                // Both "iface" and "disk" accept "+" or "," separated lists (e.g. "wlan0+enp0s31f6", "/+/mnt/data").
                const std::string rawSpec = st.diskMode ? p.getString("disk", "auto") : p.getString("iface", "eth0");
                auto items = splitSpecItems(rawSpec);
                if (items.empty()) items.push_back(st.diskMode ? "auto" : "eth0");

                double rxBps = 0.0, txBps = 0.0, autoMaxBps = 0.0;
                double sumUsedGb = 0.0, sumTotalGb = 0.0;
                bool anyUp = false;
                std::string firstRxKey;
                std::vector<double> seenDevs;

                for (const auto &item : items) {
                    const std::string prefix = resolveMetricKey(p, (st.diskMode ? "disk." : "net.") + item + ".");
                    const std::string rxKey = prefix + (st.diskMode ? "rd_bps" : "rx_bps");
                    const std::string txKey = prefix + (st.diskMode ? "wr_bps" : "tx_bps");
                    if (firstRxKey.empty()) firstRxKey = rxKey;
                    if (st.diskMode) {
                        const double dev = snapshot.getDouble(prefix + "dev_id", -1.0);
                        if (dev >= 0.0) {
                            if (std::find(seenDevs.begin(), seenDevs.end(), dev) != seenDevs.end()) continue;
                            seenDevs.push_back(dev);
                        }
                        sumUsedGb += snapshot.getDouble(prefix + "used_gb", 0.0);
                        sumTotalGb += snapshot.getDouble(prefix + "total_gb", 0.0);
                        autoMaxBps = std::max(autoMaxBps, snapshot.getDouble(prefix + "max_bps", 0.0));
                    } else {
                        anyUp = anyUp || snapshot.getBool(prefix + "up", false);
                    }
                    rxBps += snapshot.getDouble(rxKey, 0.0);
                    txBps += snapshot.getDouble(txKey, 0.0);
                }

                // Scale top: net "max_mbps" is Mbit/s; disk "max_mbs" is MB/s, else the provider's
                // per-device hint (HDD / SATA SSD / NVMe), else 1 Gbit/s.
                double maxBps = 0.0;
                if (st.diskMode) {
                    const double maxMBs = p.getDouble("max_mbs", 0.0);
                    maxBps = (maxMBs > 0.0) ? maxMBs * 1e6 : autoMaxBps;
                } else {
                    const double maxMbps = p.getDouble("max_mbps", 0.0);
                    maxBps = (maxMbps > 0.0) ? (maxMbps * 1e6 / 8.0) : 0.0;
                }
                st.scaleMaxBps = (maxBps > 0.0) ? maxBps : 125e6;
                st.cachedBool = st.diskMode || anyUp;
                if (!firstRxKey.empty() && !snapshot.contains(firstRxKey)) {
                    // No data (not polled yet, or dropped as stale): "--" and empty graphs.
                    st.cachedText = "--";
                    st.cachedSubText = "--";
                    st.cachedExtraText.clear();
                    st.cachedRxPermille = 0;
                    st.cachedTxPermille = 0;
                    st.rxHist.clear();
                    st.txHist.clear();
                    st.hasSeq = false;
                    break;
                }
                st.cachedText = formatRate(rxBps);
                st.cachedSubText = formatRate(txBps);
                if (st.diskMode && p.getBool("show_usage", false) && sumTotalGb > 0.0) {
                    const double usedPct = std::clamp((100.0 * sumUsedGb) / sumTotalGb, 0.0, 100.0);
                    st.cachedPct10 = std::clamp(static_cast<int>(usedPct * 10.0 + 0.5), 0, 1000);
                    st.cachedExtraText = formatCapacityGiB(sumUsedGb, sumTotalGb);
                } else {
                    st.cachedExtraText.clear();
                }
                if (consumeMetricSample(snapshot, p, firstRxKey, st.hasSeq, st.lastSeq)) {
                    const double curMax = std::max(rxBps, txBps);
                    st.autoPeakBps = std::max(128.0 * 1024.0, std::max(curMax, st.autoPeakBps * 0.92));
                    // One graph column per poll; keep exactly as many samples as fit across the card.
                    const size_t cap = static_cast<size_t>(std::max(16, r.w / 3 + 1));
                    st.rxHist.push_back(static_cast<float>(std::max(0.0, rxBps)));
                    st.txHist.push_back(static_cast<float>(std::max(0.0, txBps)));
                    while (st.rxHist.size() > cap) st.rxHist.erase(st.rxHist.begin());
                    while (st.txHist.size() > cap) st.txHist.erase(st.txHist.begin());
                }
                const double scaleMax = (maxBps > 0.0) ? maxBps : st.autoPeakBps;
                st.barsScaleMaxBps = scaleMax;
                st.cachedRxPermille = std::clamp(static_cast<int>((rxBps / scaleMax) * 1000.0 + 0.5), 0, 1000);
                st.cachedTxPermille = std::clamp(static_cast<int>((txBps / scaleMax) * 1000.0 + 0.5), 0, 1000);
                break;
            }

            case CardState::Kind::SensorDot: {
                if (r.w < 10 || r.h < 8) break;
                const std::string entity = p.getString("entity");
                const std::string source = resolveMetricKey(p, p.getString("source"));
                const std::string label = p.getString("label", entity);
                const std::string overflow = toLower(p.getString("overflow", "clip"));
                const std::string defaultState = toLower(p.getString("default_state", "unknown"));
                const Color onColor = p.contains("on_color") ? Color::fromHex(p.getString("on_color")) : Color::rgba(0x34, 0xc7, 0x59);
                const Color offColor = p.contains("off_color") ? Color::fromHex(p.getString("off_color")) : Color::rgba(0xff, 0x3b, 0x30);
                const Color unknownColor = p.contains("unknown_color") ? Color::fromHex(p.getString("unknown_color")) : Color::rgba(0xff, 0x9f, 0x0a);
                const int dotSize = std::clamp(p.getInt("dot_size", 5), 4, 12);
                const int fontSize = std::clamp(p.getInt("font_size", theme.fontSize), 6, 24);

                const std::string key = !source.empty() ? source : (!entity.empty() ? ("ha." + entity) : "");
                // On: true or 1; off: false or 0; anything else (an empty value: unavailable) is unknown.
                int on = -1;
                if (const SnapshotValue *v = key.empty() ? nullptr : snapshot.find(key)) {
                    if (v->type == SnapshotValue::Type::Bool) on = v->bVal ? 1 : 0;
                    else if (v->type == SnapshotValue::Type::Double && (v->dVal == 1.0 || v->dVal == 0.0)) on = v->dVal == 1.0 ? 1 : 0;
                } else if (defaultState == "on" || defaultState == "true" || defaultState == "1") {
                    on = 1;
                } else if (defaultState == "off" || defaultState == "false" || defaultState == "0") {
                    on = 0;
                }
                Color ledColor = on == 1 ? onColor : (on == 0 ? offColor : unknownColor);
                st.cachedTint = ledColor;

                const int textX = r.x + dotSize + 2;
                const int textW = std::max(0, r.right() - textX + 1);
                if (textW > 0) {
                    if (const BitmapFont *f = findBitmapFont(fontSize, false)) {
                        if (overflow == "scroll") {
                            const int fullW = fb_.measureText(*f, label);
                            if (fullW > textW) {
                                const int maxOff = fullW - textW;
                                st.scrollOffset += st.scrollDir * 4;
                                if (st.scrollOffset >= maxOff) { st.scrollOffset = maxOff; st.scrollDir = -1; }
                                else if (st.scrollOffset <= 0) { st.scrollOffset = 0; st.scrollDir = 1; }
                            } else {
                                st.scrollOffset = 0;
                            }
                            st.cachedText = label;
                        } else if (overflow == "clip") {
                            st.cachedText = label;
                        } else {
                            st.cachedText = fb_.elideText(*f, label, textW);
                        }
                    }
                }
                break;
            }

            case CardState::Kind::HaSensor: {
                const std::string entity = p.getString("entity");
                const std::string prefix = p.getString("prefix");
                const std::string unit = p.getString("unit");
                const int precision = p.getInt("precision", 1);
                const uint64_t minUpdateMs = static_cast<uint64_t>(std::max(0, p.getInt("min_update_ms", 10000)));

                if (!st.hasThrottle || minUpdateMs == 0 || (nowMs - st.lastThrottleMs) >= minUpdateMs) {
                    const std::string key = "ha." + entity;
                    std::string valText = "--";
                    bool hasEntityData = false;
                    if (!entity.empty() && snapshot.contains(key)) {
                        hasEntityData = true;
                        const SnapshotValue *v = snapshot.find(key);
                        if (v->type == SnapshotValue::Type::Double) {
                            const std::string u = unit.empty()
                                ? std::string(haUnitText(static_cast<int>(snapshot.getDouble(key + ".unit_of_measurement", 0.0))))
                                : unit;
                            valText = formatFixed(v->dVal, precision, u);
                        } else if (v->type == SnapshotValue::Type::Bool) {
                            valText = v->bVal ? "on" : "off";
                        }
                    }
                    st.cachedText = prefix.empty() ? valText : (prefix + " " + valText);
                    if (hasEntityData) {
                        st.lastThrottleMs = nowMs;
                        st.hasThrottle = true;
                    }
                }
                break;
            }

            case CardState::Kind::PipeWireErrors: {
                if (pipeWire_) {
                    const std::string outMatch = p.getString("out_match", "alsa_output.");
                    const std::string inMatch = p.getString("in_match", "alsa_input.");
                    st.cachedPw = pipeWire_->queryErrors(outMatch, inMatch);
                } else {
                    PipeWireErrorCounts c;
                    c.connected = snapshot.getBool("pw.connected", false);
                    c.out1m = static_cast<uint32_t>(std::max(0.0, snapshot.getDouble("pw.out.1m", 0.0)));
                    c.out10m = static_cast<uint32_t>(std::max(0.0, snapshot.getDouble("pw.out.10m", 0.0)));
                    c.outTotal = static_cast<uint32_t>(std::max(0.0, snapshot.getDouble("pw.out.total", 0.0)));
                    c.in1m = static_cast<uint32_t>(std::max(0.0, snapshot.getDouble("pw.in.1m", 0.0)));
                    c.in10m = static_cast<uint32_t>(std::max(0.0, snapshot.getDouble("pw.in.10m", 0.0)));
                    c.inTotal = static_cast<uint32_t>(std::max(0.0, snapshot.getDouble("pw.in.total", 0.0)));
                    st.cachedPw = c;
                }
                break;
            }

            case CardState::Kind::Placeholder:
            case CardState::Kind::PageSwitcher:
            case CardState::Kind::Spacer:
            case CardState::Kind::Button:
                break;
        }
    }
}

void DashboardView::renderStrip(const Snapshot &snapshot, int y, int lineCount) {
    fb_.setStripWindow(y, lineCount);
    if (fb_.stripHeight() <= 0) return;

    const auto &cfg = config();
    fb_.clear(cfg.theme.background);

    const int stripY0 = fb_.stripY();
    const int stripY1 = stripY0 + fb_.stripHeight();
    const ThemeConfig &theme = cfg.theme;

    for (auto &stPtr : cards_) {
        CardState &st = *stPtr;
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
        const ParamMap &p = st.col->cardParams;

        switch (st.kind) {
            case CardState::Kind::Clock: {
                (void)snapshot;
                const bool showIcon = p.getBool("show_icon", true);
                const std::string iconName = p.getString("icon", "clock");
                const int iconSize = p.getInt("icon_size", 14);
                const int timeSize = p.getInt("time_size", std::max(16, theme.fontSize));
                const int dateSize = p.getInt("date_size", theme.fontSize);
                const Color timeColor = p.contains("color") ? Color::fromHex(p.getString("color"), theme.foreground) : theme.foreground;
                const Color dateColor = p.contains("date_color") ? Color::fromHex(p.getString("date_color"), theme.muted) : theme.muted;
                const uint8_t align = p.contains("text_alignment") ? parseAlignment(p.getString("text_alignment")) : (AlignLeft | AlignVCenter);

                int x = r.x;
                if (showIcon && !iconName.empty()) {
                    if (const IconAsset *ic = findIconAsset(iconName, iconSize)) {
                        fb_.drawIcon(x, r.y + (r.h - ic->size) / 2, *ic, theme.accent);
                        x += ic->size + 4;
                    }
                }
                const Rect textBox{x, r.y, std::max(0, r.x + r.w - x), r.h};
                const BitmapFont *tf = !st.cachedText.empty() ? findBitmapFont(timeSize, true) : nullptr;
                const BitmapFont *df = !st.cachedSubText.empty() ? findBitmapFont(dateSize, false) : nullptr;
                if (tf && df) {
                    const int totalH = tf->lineHeight + df->lineHeight;
                    const int y0 = textBox.y + (textBox.h - totalH) / 2;
                    if (stripY1 > y0 && stripY0 < y0 + tf->lineHeight) {
                        fb_.drawText({textBox.x, y0, textBox.w, tf->lineHeight}, *tf, st.cachedText, timeColor, align);
                    }
                    if (stripY1 > y0 + tf->lineHeight && stripY0 < y0 + totalH) {
                        fb_.drawText({textBox.x, y0 + tf->lineHeight, textBox.w, df->lineHeight}, *df, st.cachedSubText, dateColor, align);
                    }
                } else if (tf) {
                    fb_.drawText(textBox, *tf, st.cachedText, timeColor, align);
                } else if (df) {
                    fb_.drawText(textBox, *df, st.cachedSubText, dateColor, align);
                }
                break;
            }

            case CardState::Kind::Weather: {
                const std::string unit = p.getString("unit", "°C");
                const int fontSize = p.getInt("font_size", theme.fontSize);
                const bool bold = p.getBool("bold", false);
                const int iconSize = p.getInt("icon_size", fontSize);
                const int spacing = p.getInt("spacing", 3);

                const IconAsset *ic = findIconAsset(st.cachedIcon, iconSize);
                const BitmapFont *fnt = findBitmapFont(fontSize, bold);
                drawIconTextRow(fb_, r, ic, st.cachedTint.valid ? st.cachedTint : theme.accent,
                                fnt, st.cachedText.empty() ? ("--" + unit) : st.cachedText, theme.foreground, spacing);
                break;
            }

            case CardState::Kind::BtopBar: {
                if (r.w < 16 || r.h < 14) break;
                const std::string label = p.getString("label", p.getString("source"));
                const std::string iconName = p.getString("icon");
                const bool showGraph = p.getBool("show_graph", true);
                const bool showBar = p.getBool("show_bar", true);
                const int fontSize = std::max(6, p.getInt("font_size", theme.fontSize));
                const Color fixedColor = p.contains("color") ? Color::fromHex(p.getString("color")) : Color::invalid();
                const int pct10 = st.cachedPct10;
                const std::string &detail = st.cachedText;

                const bool compact = (r.h < 24);
                const int headerH = compact ? fontSize : std::max(14, fontSize + 2);
                const int gap = compact ? 1 : 2;
                const int autoBarH = (r.h < 22) ? std::max(3, r.h - headerH - gap) : 7;
                const int defaultBarH = theme.barHeight > 0 ? theme.barHeight : autoBarH;
                const int barH = showBar ? std::clamp(p.getInt("bar_height", defaultBarH), 2, 16) : 0;
                const std::string barStyle = toLower(p.getString("bar_style", theme.barStyle));

                if (stripY1 > r.y && stripY0 < r.y + headerH) {
                    int x = r.x;
                    if (!iconName.empty()) {
                        if (const IconAsset *ic = findIconAsset(iconName, 12)) {
                            fb_.drawIcon(x, r.y + (headerH - ic->size) / 2, *ic, theme.accent);
                            x += ic->size + 4;
                        }
                    }

                    const BitmapFont *labelFont = findBitmapFont(fontSize, true);
                    const BitmapFont *detailFont = findBitmapFont(fontSize, false);
                    const int detailW = detailFont ? fb_.measureText(*detailFont, detail) : 0;

                    if (detailFont) {
                        fb_.drawText({r.right() - detailW, r.y, detailW + 1, headerH},
                                     *detailFont, detail, btopThermalColor10(pct10), AlignRight | AlignVCenter);
                    }
                    if (labelFont) {
                        const int availLabelW = std::max(0, r.right() - detailW - 4 - x);
                        const Rect labelRect{x, r.y, availLabelW, headerH};
                        fb_.setClip(labelRect);
                        fb_.drawText(labelRect, *labelFont, label, theme.foreground, AlignLeft | AlignVCenter);
                        fb_.setClip(r);
                    }
                }

                int yTop = r.y + headerH + gap;
                const int graphH = r.bottom() - yTop - (showBar ? (barH + gap) : 0);
                if (showGraph && graphH >= 6 && stripY1 > yTop && stripY0 < yTop + graphH) {
                    const Rect graphRect{r.x, yTop, r.w, graphH};
                    fb_.fillRect(graphRect, Color::rgba(10, 15, 22, 160));

                    const int colW = 2, colStep = 3;
                    const int maxCols = std::max(1, graphRect.w / colStep);
                    const int histSize = static_cast<int>(st.history.size());
                    const int startIdx = std::max(0, histSize - maxCols);

                    int gx = graphRect.right() - ((histSize - startIdx) * colStep) + 1;
                    if (gx < graphRect.x) gx = graphRect.x;
                    for (int i = startIdx; i < histSize; ++i) {
                        const int val10 = static_cast<int>(st.history[i]);
                        int h = (val10 * graphRect.h + 500) / 1000;
                        if (val10 >= 5 && h == 0) h = 1;
                        if (h > 0) {
                            const int barTop = graphRect.bottom() - h + 1;
                            if (stripY1 > barTop) {
                                const Color c = fixedColor.valid ? fixedColor : btopThermalColor10(val10);
                                fb_.fillRect({gx, barTop, colW, h}, c);
                            }
                        }
                        gx += colStep;
                    }
                }

                if (showBar) {
                    const int barY = r.bottom() - barH + 1;
                    if (stripY1 > barY && stripY0 < barY + barH) {
                        const Color track = Color::rgba(30, 41, 54);
                        const int fillW = (pct10 * r.w + 500) / 1000;
                        if (barStyle == "solid") {
                            // One continuous fill in the colour of the current value.
                            const Color c = fixedColor.valid ? fixedColor : btopThermalColor10(pct10);
                            fb_.fillRect({r.x, barY, r.w, barH}, track);
                            if (fillW > 0) fb_.fillRect({r.x, barY, fillW, barH}, c);
                        } else if (barStyle == "gradient") {
                            // Continuous fill; each column takes the colour of its position on the scale.
                            fb_.fillRect({r.x, barY, r.w, barH}, track);
                            for (int i = 0; i < fillW; ++i) {
                                const Color c = fixedColor.valid
                                                    ? fixedColor
                                                    : btopThermalColor10(((i + 1) * 1000) / std::max(1, r.w));
                                fb_.fillRect({r.x + i, barY, 1, barH}, c);
                            }
                        } else if (barStyle == "rail") {
                            // A 1 px rail across the width, the filled part drawn full height on top.
                            const Color c = fixedColor.valid ? fixedColor : btopThermalColor10(pct10);
                            fb_.fillRect({r.x, barY + (barH - 1) / 2, r.w, 1}, track);
                            if (fillW > 0) fb_.fillRect({r.x, barY, fillW, barH}, c);
                        } else {
                            // "segments" (default): btop-style blocks coloured by position.
                            const int segW = 3, segStep = 4;
                            const int segCount = std::max(1, r.w / segStep);
                            const int litCount = (pct10 * segCount + 500) / 1000;
                            for (int i = 0; i < segCount; ++i) {
                                const int sx = r.x + i * segStep;
                                const int segPct10 = ((i + 1) * 1000) / segCount;
                                const Color c = (i < litCount)
                                                    ? (fixedColor.valid ? fixedColor : btopThermalColor10(segPct10))
                                                    : track;
                                fb_.fillRect({sx, barY, segW, barH}, c);
                            }
                        }
                    }
                }
                break;
            }

            case CardState::Kind::NetActivity: {
                if (r.w < 40 || r.h < 22) break;
                const std::string label = p.getString("label", st.diskMode ? p.getString("disk") : p.getString("iface", "eth0"));
                const std::string iconName = p.getString("icon", st.diskMode ? "" : "lan");
                const int fontSize = std::max(6, p.getInt("font_size", theme.fontSize));

                const bool compactH = (r.h < 28);
                const int headerH = compactH ? fontSize : std::max(14, fontSize + 2);
                const BitmapFont *rf = findBitmapFont(fontSize, false);
                const BitmapFont *lf = findBitmapFont(fontSize, true);
                const std::string style = toLower(p.getString("style", "graph"));
                const int bodyY = r.y + headerH + (compactH ? 1 : 2);
                const int graphH = r.bottom() - bodyY + 1;
                const int textH = rf ? std::max(rf->lineHeight, fontSize) : fontSize;
                const bool graphStyle = (style != "bars" && graphH >= 12);
                const std::string rxTxt = (st.diskMode ? "R" : "\u2193") + st.cachedText;
                const std::string txTxt = (st.diskMode ? "W" : "\u2191") + st.cachedSubText;
                // Short wide graphs put rates in the header; narrow cards keep the header for the label/usage
                // and place rates in opposite graph corners so nothing clips.
                bool ratesInHeader = graphStyle && graphH < 2 * textH + 10 && st.cachedExtraText.empty();
                if (ratesInHeader && rf) {
                    int iconW = 0;
                    if (!iconName.empty()) {
                        if (const IconAsset *ic = findIconAsset(iconName, 12)) iconW = ic->size + 4;
                    }
                    const int lblW = lf ? fb_.measureText(*lf, label) : 0;
                    // Check worst-case 6-char rate width ("↓99.9M") so rates never jump between header and graph.
                    const int worstRateW = fb_.measureText(*rf, "\u219399.9M");
                    const int rightPad = st.diskMode ? 0 : 11;
                    if (iconW + lblW + 4 + worstRateW + 4 + worstRateW + rightPad > r.w) {
                        ratesInHeader = false;
                    }
                }
                const double scaleMaxForBars = st.barsScaleMaxBps;

                const std::string scale = toLower(p.getString("scale", "log"));
                const double linkBps = st.scaleMaxBps;
                const double logMin = std::max(1.0, p.getDouble("log_min_bps", st.diskMode ? 4096.0 : 1000.0));
                const double logMax = std::max(logMin * 10.0, linkBps);
                const double lMin = std::log10(logMin), lSpan = std::log10(logMax) - lMin;

                const int colW = 2, colStep = 3;
                const int maxCols = std::max(1, r.w / colStep);
                const int n = static_cast<int>(std::min(st.rxHist.size(), st.txHist.size()));
                const int start = std::max(0, n - maxCols);

                // "window": per-direction max over what is on screen, so a burst stops
                // dominating as soon as it scrolls off. Floor keeps idle noise from filling it.
                double winRx = 1024.0, winTx = 1024.0;
                if (scale == "window") {
                    for (int i = start; i < n; ++i) {
                        winRx = std::max(winRx, static_cast<double>(st.rxHist[i]));
                        winTx = std::max(winTx, static_cast<double>(st.txHist[i]));
                    }
                }
                auto frac = [&](double v, double winMax) -> double {
                    if (v <= 0.0) return 0.0;
                    if (scale == "window") return std::clamp(v / winMax, 0.0, 1.0);
                    if (scale == "linear") return std::clamp(v / linkBps, 0.0, 1.0);
                    return std::clamp((std::log10(v) - lMin) / lSpan, 0.0, 1.0);  // log
                };
                // Colour by intensity on the same scale the graph uses (bars style: linear to max).
                auto pmOf = [&](double v, double winMax) {
                    const double f = (style == "bars") ? (v / std::max(1.0, scaleMaxForBars)) : frac(v, winMax);
                    return std::clamp(static_cast<int>(f * 1000.0 + 0.5), 0, 1000);
                };
                const double curRx = st.rxHist.empty() ? 0.0 : st.rxHist.back();
                const double curTx = st.txHist.empty() ? 0.0 : st.txHist.back();
                const Color rxNowCol = activityRxColor10(pmOf(curRx, winRx));
                const Color txNowCol = activityTxColor10(pmOf(curTx, winTx));

                if (stripY1 > r.y && stripY0 < r.y + headerH) {
                    int x = r.x;
                    if (!iconName.empty()) {
                        if (const IconAsset *ic = findIconAsset(iconName, 12)) {
                            fb_.drawIcon(x, r.y + (headerH - ic->size) / 2, *ic, theme.accent);
                            x += ic->size + 4;
                        }
                    }
                    int labelRight = st.diskMode ? r.right() : r.right() - 11;  // leave room for the state dot
                    if (ratesInHeader && rf) {
                        const int txW = fb_.measureText(*rf, txTxt);
                        const int rxW = fb_.measureText(*rf, rxTxt);
                        const int txX = labelRight - txW + 1;
                        const int rxX = txX - 4 - rxW;
                        fb_.drawText({txX, r.y, txW, headerH}, *rf, txTxt, txNowCol, AlignLeft | AlignVCenter);
                        fb_.drawText({rxX, r.y, rxW, headerH}, *rf, rxTxt, rxNowCol, AlignLeft | AlignVCenter);
                        labelRight = rxX - 4;
                    } else if (!st.cachedExtraText.empty() && rf) {
                        const int exW = fb_.measureText(*rf, st.cachedExtraText);
                        fb_.drawText({labelRight - exW, r.y, exW + 1, headerH},
                                     *rf, st.cachedExtraText, btopThermalColor10(st.cachedPct10), AlignRight | AlignVCenter);
                        labelRight -= exW + 4;
                    }
                    if (lf) {
                        const Rect lr{x, r.y, std::max(0, labelRight - x + 1), headerH};
                        fb_.setClip(lr);
                        fb_.drawText(lr, *lf, label, theme.foreground, AlignLeft | AlignVCenter);
                        fb_.setClip(r);
                    }

                    const Color stateColor = st.cachedBool ? Color::rgba(0x34, 0xc7, 0x59) : Color::rgba(0xff, 0x3b, 0x30);
                    if (!st.diskMode) fb_.fillCircle(static_cast<float>(r.right() - 4),
                                   static_cast<float>(r.y) + headerH / 2.0f,
                                   3.0f, stateColor);
                }

                const int rowH = std::max(10, (r.bottom() - bodyY + 1) / 2);

                // --- "graph" style (default): mirrored rx-up / tx-down history -------------------
                if (graphStyle) {
                    const Rect g{r.x, bodyY, r.w, graphH};
                    if (stripY1 <= g.y || stripY0 >= g.y + g.h) break;
                    fb_.fillRect(g, Color::rgba(10, 15, 22, 160));
                    const int midY = g.y + g.h / 2;     // rx grows up from here, tx grows down from midY + 1
                    const int halfUp = midY - g.y;      // rows available above the centre line
                    const int halfDown = g.bottom() - midY;


                    // Faint decade lines (log) / quarter lines (linear scales), mirrored: each mark is
                    // a pair the same distance above and below the centre line, or nothing. Marks
                    // that would crowd the centre (< 3 px) or touch the graph edges are dropped.
                    const Color gridCol = Color::rgba(40, 52, 66, 200);
                    auto hline = [&](int y) {
                        if (y >= stripY0 && y < stripY1) fb_.fillRect({g.x, y, g.w, 1}, gridCol);
                    };
                    const int halfMin = std::min(halfUp, halfDown);
                    auto mark = [&](double f) {
                        const int k = static_cast<int>(f * halfMin + 0.5);
                        if (k < 3 || k >= halfMin) return;
                        hline(midY - k);
                        hline(midY + k);
                    };
                    if (scale == "log") {
                        // One line per decade, thinned so lines stay >= 6 px apart on short graphs.
                        const double pxPerDecade = halfMin / std::max(0.1, lSpan);
                        const double stepDec = std::max(1.0, std::ceil(6.0 / std::max(0.1, pxPerDecade)));
                        for (double d = std::ceil(lMin); d < lMin + lSpan; d += stepDec) {
                            mark((d - lMin) / lSpan);
                        }
                    } else {
                        for (int q = 1; q < 4; ++q) mark(q / 4.0);
                    }
                    hline(midY);

                    int gx = g.right() - (n - start) * colStep + 1;
                    for (int i = start; i < n; ++i, gx += colStep) {
                        if (gx < g.x) continue;
                        const double fr = frac(st.rxHist[i], winRx);
                        const double ft = frac(st.txHist[i], winTx);
                        int hu = static_cast<int>(fr * halfUp + 0.5);
                        int hd = static_cast<int>(ft * halfDown + 0.5);
                        if (st.rxHist[i] > 0.0f && hu == 0 && fr > 0.0) hu = 1;
                        if (st.txHist[i] > 0.0f && hd == 0 && ft > 0.0) hd = 1;
                        if (hu > 0) fb_.fillRect({gx, midY - hu + 1, colW, hu}, activityRxColor10(static_cast<int>(fr * 1000.0 + 0.5)));
                        if (hd > 0) fb_.fillRect({gx, midY + 1, colW, hd}, activityTxColor10(static_cast<int>(ft * 1000.0 + 0.5)));
                    }

                    // Current rates in the corners, on a dark backing so they read over the graph.
                    if (rf && !ratesInHeader) {
                        const int th = rf->lineHeight > 0 ? rf->lineHeight : fontSize;
                        auto labelAt = [&](const std::string &txt, int xPos, int yPos, uint8_t hAlign, Color c) {
                            const int tw = std::min(g.w, fb_.measureText(*rf, txt) + 2);
                            const Rect box{xPos, yPos, tw, std::min(th, g.h)};
                            if (box.y + box.h <= stripY0 || box.y >= stripY1) return;
                            fb_.fillRect(box, Color::rgba(10, 15, 22, 200));
                            fb_.drawText(box, *rf, txt, c, hAlign | AlignVCenter);
                        };
                        if (g.h >= 2 * th + 2) {
                            const int rxW = std::min(g.w, fb_.measureText(*rf, rxTxt) + 4);
                            const int txW = std::min(g.w, fb_.measureText(*rf, txTxt) + 4);
                            labelAt(rxTxt, g.right() - rxW + 1, g.y + 1, AlignRight, rxNowCol);
                            labelAt(txTxt, g.right() - txW + 1, g.bottom() - th, AlignRight, txNowCol);
                        } else {
                            // Compact narrow graph: stagger RX top-left and TX bottom-right so neither overlaps.
                            const int txW = std::min(g.w, fb_.measureText(*rf, txTxt) + 2);
                            labelAt(rxTxt, g.x + 1, g.y, AlignLeft, rxNowCol);
                            labelAt(txTxt, g.right() - txW + 1, std::max(g.y, g.bottom() - th + 1), AlignRight, txNowCol);
                        }
                    }
                    break;
                }

                auto drawSegRow = [&](const Rect &rowRect, const std::string &glyph, const std::string &rateText, int ratioPermille, Color (*ramp)(int)) {
                    if (!rf || stripY1 <= rowRect.y || stripY0 >= rowRect.y + rowRect.h) return;
                    const int prefixW = std::max(10, fb_.measureText(*rf, glyph) + 2);
                    const int rateW = std::max(40, fb_.measureText(*rf, rateText) + 2);
                    const int barX = rowRect.x + prefixW;
                    const int barW = std::max(10, rowRect.w - prefixW - rateW - 2);
                    const int barH = 6;
                    const int barY = rowRect.y + (rowRect.h - barH) / 2;

                    fb_.drawText({rowRect.x, rowRect.y, prefixW, rowRect.h}, *rf, glyph, ramp(ratioPermille), AlignLeft | AlignVCenter);

                    if (stripY1 > barY && stripY0 < barY + barH) {
                        const int segW = 2, segStep = 3;
                        const int segCount = std::max(1, barW / segStep);
                        const int litCount = std::clamp((ratioPermille * segCount + 500) / 1000, 0, segCount);
                        const Color track = Color::rgba(30, 41, 54);
                        for (int i = 0; i < segCount; ++i) {
                            fb_.fillRect({barX + i * segStep, barY, segW, barH},
                                         i < litCount ? ramp(((i + 1) * 1000) / segCount) : track);
                        }
                    }
                    fb_.drawText({rowRect.right() - rateW + 1, rowRect.y, rateW, rowRect.h}, *rf, rateText, theme.foreground, AlignRight | AlignVCenter);
                };

                drawSegRow({r.x, bodyY, r.w, rowH}, st.diskMode ? "R" : "↓", st.cachedText, st.cachedRxPermille, activityRxColor10);
                drawSegRow({r.x, bodyY + rowH, r.w, r.bottom() - (bodyY + rowH) + 1}, st.diskMode ? "W" : "↑", st.cachedSubText, st.cachedTxPermille, activityTxColor10);
                break;
            }

            case CardState::Kind::SensorDot: {
                if (r.w < 10 || r.h < 8) break;
                const std::string overflow = toLower(p.getString("overflow", "clip"));
                const int dotSize = std::clamp(p.getInt("dot_size", 5), 4, 12);
                const int fontSize = std::clamp(p.getInt("font_size", theme.fontSize), 6, 24);
                const Color ledColor = st.cachedTint.valid ? st.cachedTint : Color::rgba(0xff, 0x9f, 0x0a);

                const float cy = static_cast<float>(r.y) + r.h / 2.0f;
                const float cx = static_cast<float>(r.x) + dotSize / 2.0f;
                Color halo = ledColor;
                halo.a = 70;
                fb_.fillCircle(cx, cy, dotSize / 2.0f + 1.5f, halo);
                fb_.fillCircle(cx, cy, dotSize / 2.0f, ledColor);

                const int textX = r.x + dotSize + 2;
                const int textW = std::max(0, r.right() - textX + 1);
                if (textW <= 0) break;

                if (const BitmapFont *f = findBitmapFont(fontSize, false)) {
                    const Rect textRect{textX, r.y, textW, r.h};
                    fb_.setClip(textRect);
                    const int xOff = (overflow == "scroll") ? -st.scrollOffset : 0;
                    fb_.drawText(textRect, *f, st.cachedText, theme.foreground, AlignLeft | AlignVCenter, xOff);
                }
                break;
            }

            case CardState::Kind::HaSensor: {
                const std::string iconName = p.getString("icon", "home");
                const int iconSize = p.getInt("icon_size", 12);
                const int fontSize = p.getInt("font_size", theme.fontSize);
                const bool bold = p.getBool("bold", false);
                const int spacing = p.getInt("spacing", 3);

                const IconAsset *ic = findIconAsset(iconName, iconSize);
                const BitmapFont *fnt = findBitmapFont(fontSize, bold);
                drawIconTextRow(fb_, r, ic, theme.accent, fnt, st.cachedText.empty() ? "--" : st.cachedText, theme.foreground, spacing);
                break;
            }

            case CardState::Kind::Placeholder: {
                const std::string label = p.getString("label", std::string(st.col->cardType));
                const std::string iconName = p.getString("icon");
                const int fontSize = p.getInt("font_size", theme.fontSize);
                const bool bold = p.getBool("bold", true);
                const int iconSize = p.getInt("icon_size", fontSize);
                const bool showIcon = p.getBool("show_icon", true);
                const int spacing = p.getInt("spacing", 3);

                const IconAsset *ic = (showIcon && !iconName.empty()) ? findIconAsset(iconName, iconSize) : nullptr;
                const BitmapFont *fnt = findBitmapFont(fontSize, bold);
                drawIconTextRow(fb_, r, ic, theme.accent, fnt, label, theme.foreground, spacing);
                break;
            }

            case CardState::Kind::Button: {
                // A tap target (see "tap_action"): an icon, centred, with an optional label.
                const std::string iconName = p.getString("icon", "back");
                const std::string label = p.getString("label");
                const int fontSize = p.getInt("font_size", theme.fontSize);
                const IconAsset *ic = findIconAsset(iconName, p.getInt("icon_size", 12));
                if (label.empty()) {
                    if (ic) fb_.drawIcon(r.x + (r.w - ic->size) / 2, r.y + (r.h - ic->size) / 2, *ic, theme.accent);
                } else {
                    drawIconTextRow(fb_, r, ic, theme.accent, findBitmapFont(fontSize, p.getBool("bold", false)),
                                    label, theme.foreground, p.getInt("spacing", 3));
                }
                break;
            }

            case CardState::Kind::PageSwitcher: {
                const int n = static_cast<int>(cfg.pages.size());
                if (n <= 0) break;
                const int gap = std::max(0, p.getInt("gap", 4));
                const int fontSize = std::clamp(p.getInt("font_size", std::min(12, theme.fontSize)), 6, 24);
                const bool showIndex = p.getBool("show_index", false);
                const std::string activeNpName = p.getString("active_ninepatch", ":/dashboard/frames/accent.9.png");
                const std::string inactiveNpName = p.getString("inactive_ninepatch", ":/dashboard/frames/compact.9.png");
                const NinePatchAsset *activeNp = (toLower(activeNpName) != "none") ? findNinePatchAsset(activeNpName) : nullptr;
                const NinePatchAsset *inactiveNp = (toLower(inactiveNpName) != "none") ? findNinePatchAsset(inactiveNpName) : nullptr;
                const Color activeColor = p.contains("active_color")
                                              ? Color::fromHex(p.getString("active_color"), theme.foreground)
                                              : theme.foreground;
                const Color inactiveColor = p.contains("inactive_color")
                                                ? Color::fromHex(p.getString("inactive_color"), theme.muted)
                                                : theme.muted;

                const auto tabs = computePageTabRects(r, n + static_cast<int>(st.links.size()), gap);
                for (int i = 0; i < n; ++i) {
                    const bool active = (i == currentPage_);
                    const Rect &tr = tabs[i];
                    if (tr.empty()) continue;

                    fb_.setClip(tr);
                    if (fb_.clip().empty()) continue;
                    const NinePatchAsset *np = active ? activeNp : inactiveNp;
                    if (np) {
                        fb_.drawNinePatch(tr, *np);
                    } else {
                        fb_.fillRect(tr, active ? Color::rgba(theme.accent.r, theme.accent.g, theme.accent.b, 55)
                                                : Color::rgba(22, 31, 42, 200));
                    }
                    if (active) {
                        const int barH = 2;
                        fb_.fillRect({tr.x + 4, tr.bottom() - barH, std::max(1, tr.w - 8), barH}, theme.accent);
                    }

                    std::string label(cfg.pages[i].name);
                    if (label.empty()) label = std::to_string(i + 1);
                    if (showIndex) label = std::to_string(i + 1) + " " + label;

                    if (const BitmapFont *fnt = findBitmapFont(fontSize, active)) {
                        const Rect textBox{tr.x + 3, tr.y, std::max(0, tr.w - 6), tr.h};
                        const std::string fit = fb_.elideText(*fnt, label, textBox.w);
                        fb_.drawText(textBox, *fnt, fit, active ? activeColor : inactiveColor, AlignCenter);
                    }
                }
                // "links" tabs: drawn like inactive pages.
                for (size_t li = 0; li < st.links.size(); ++li) {
                    const Rect &tr = tabs[static_cast<size_t>(n) + li];
                    if (tr.empty()) continue;
                    fb_.setClip(tr);
                    if (fb_.clip().empty()) continue;
                    if (inactiveNp) fb_.drawNinePatch(tr, *inactiveNp);
                    else fb_.fillRect(tr, Color::rgba(22, 31, 42, 200));
                    if (const BitmapFont *fnt = findBitmapFont(fontSize, false)) {
                        const Rect textBox{tr.x + 3, tr.y, std::max(0, tr.w - 6), tr.h};
                        fb_.drawText(textBox, *fnt, fb_.elideText(*fnt, st.links[li].label, textBox.w), inactiveColor,
                                     AlignCenter);
                    }
                }
                fb_.setClip(r);
                break;
            }

            case CardState::Kind::PipeWireErrors: {
                if (r.w < 24 || r.h < 18) break;
                const int defaultFontSize = (!p.contains("font_size") && (r.h < 28 || r.w < 126)) ? 12 : theme.fontSize;
                const int fontSize = std::clamp(p.getInt("font_size", defaultFontSize), 6, 24);
                const int iconSize = std::clamp(p.getInt("icon_size", fontSize), 8, 24);
                const std::string iconName = p.getString("icon", "speaker");
                const std::string label = p.getString("label", "ERR");
                const std::string outLabel = p.getString("out_label", "OUT:");
                const std::string inLabel = p.getString("in_label", "IN:");
                const Color alertColor = p.contains("alert_color")
                                             ? Color::fromHex(p.getString("alert_color"), Color::rgba(0xff, 0x3b, 0x30))
                                             : Color::rgba(0xff, 0x3b, 0x30);
                const Color iconColor = p.contains("icon_color")
                                            ? Color::fromHex(p.getString("icon_color"), theme.accent)
                                            : theme.accent;
                const Color labelColor = p.contains("label_color")
                                             ? Color::fromHex(p.getString("label_color"), theme.foreground)
                                             : theme.foreground;

                const BitmapFont *valFont = findBitmapFont(fontSize, false);
                const BitmapFont *boldFont = findBitmapFont(fontSize, true);
                const IconAsset *ic = !iconName.empty() ? findIconAsset(iconName, iconSize) : nullptr;

                const int row1H = r.h / 2;
                const int row2H = r.h - row1H;
                const int row1Y = r.y;
                const int row2Y = r.y + row1H;

                const int iconW = ic ? ic->size : 0;
                const int errW = boldFont ? fb_.measureText(*boldFont, label)
                                          : (valFont ? fb_.measureText(*valFont, label) : 0);
                const int leftColW = std::max(iconW, errW) + 2;
                const int leftX = r.x + ((r.w >= leftColW + 92) ? 2 : 0);
                const int colGap = (r.w >= leftColW + 84) ? 6 : 3;

                if (ic && stripY1 > row1Y && stripY0 < row1Y + row1H) {
                    const int ix = leftX + (leftColW - ic->size) / 2;
                    const int iy = row1Y + (row1H - ic->size) / 2;
                    fb_.drawIcon(ix, iy, *ic, iconColor);
                }
                if (const BitmapFont *lf = boldFont ? boldFont : valFont) {
                    if (stripY1 > row2Y && stripY0 < row2Y + row2H) {
                        fb_.drawText({leftX, row2Y, leftColW, row2H}, *lf, label, labelColor, AlignCenter);
                    }
                }

                const int rightX = leftX + leftColW + colGap;
                const int rightPad = (r.w >= leftColW + 92) ? 2 : 0;
                const int rightEdge = r.right() + 1 - rightPad;
                const int rightW = std::max(0, rightEdge - rightX);
                if (valFont && rightW > 0) {
                    const int spaceW = (rightW >= fb_.measureText(*valFont, outLabel) + 4 + fb_.measureText(*valFont, "0/0/0")) ? 4 : 1;

                    auto drawCounterRow = [&](int ry, int rh, const std::string &prefix,
                                              uint32_t c1m, uint32_t c10m, uint32_t cTot) {
                        if (stripY1 <= ry || stripY0 >= ry + rh) return;
                        const int prefixW = fb_.measureText(*valFont, prefix);
                        fb_.setClip({rightX, ry, rightW, rh});
                        if (!st.cachedPw.connected) {
                            const std::string disc = "-/-/-";
                            const int valW = fb_.measureText(*valFont, disc);
                            const int startX = std::max(rightX, rightEdge - (prefixW + spaceW + valW));
                            fb_.drawText({startX, ry, prefixW, rh}, *valFont, prefix, theme.muted,
                                         AlignLeft | AlignVCenter);
                            fb_.drawText({startX + prefixW + spaceW, ry, valW, rh}, *valFont, disc, theme.muted,
                                         AlignLeft | AlignVCenter);
                        } else {
                            const std::string s1 = std::to_string(c1m);
                            const std::string sRest = "/" + std::to_string(c10m) + "/" + std::to_string(cTot);
                            const BitmapFont *f1 = (c1m > 0 && boldFont) ? boldFont : valFont;
                            const Color col1 = (c1m > 0) ? alertColor : theme.foreground;
                            const int w1 = fb_.measureText(*f1, s1);
                            const int wRest = fb_.measureText(*valFont, sRest);
                            const int totalW = prefixW + spaceW + w1 + wRest;
                            const int startX = std::max(rightX, rightEdge - totalW);
                            fb_.drawText({startX, ry, prefixW, rh}, *valFont, prefix, theme.muted,
                                         AlignLeft | AlignVCenter);
                            const int numX = startX + prefixW + spaceW;
                            fb_.drawText({numX, ry, w1, rh}, *f1, s1, col1, AlignLeft | AlignVCenter);
                            fb_.drawText({numX + w1, ry, wRest, rh}, *valFont, sRest, theme.foreground,
                                         AlignLeft | AlignVCenter);
                        }
                        fb_.setClip(r);
                    };

                    drawCounterRow(row1Y, row1H, outLabel, st.cachedPw.out1m, st.cachedPw.out10m, st.cachedPw.outTotal);
                    drawCounterRow(row2Y, row2H, inLabel, st.cachedPw.in1m, st.cachedPw.in10m, st.cachedPw.inTotal);
                }
                break;
            }

            case CardState::Kind::Spacer:
                break;
        }
    }

    fb_.resetClip();
}

void DashboardView::render(const Snapshot &snapshot, uint64_t nowMs, std::time_t nowWallSec) {
    prepareFrame(snapshot, nowMs, nowWallSec);
    renderStrip(snapshot, 0, fb_.bufferHeight());
}

}  // namespace yad
