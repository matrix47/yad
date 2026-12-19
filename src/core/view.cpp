#include "yad/view.hpp"
#include "yad/text_buf.hpp"
#include "yad/assets.hpp"
#include "yad/detail_format.hpp"
#include "yad/ha_values.hpp"
#include "yad/platform.hpp"
#include "yad/providers.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

// Cards resolve their params and snapshot keys once, when the page is built (rebuildPage), and
// format text into fixed buffers: preparing and rendering a frame allocate nothing.

namespace yad {

namespace {

using KeyName = KeyBuf<200>;

// rawKey with the card's host prefix ("nas.") unless it is local or already prefixed, into out.
std::string_view resolveMetricKey(const ParamMap &p, std::string_view rawKey, KeyName &out) {
    out.resize(0);
    if (rawKey.empty()) return {};
    const std::string_view host =
        trimView(p.contains("node_exporter") ? p.getText("node_exporter") : p.getText("source_host"));
    const bool prefixed =
        rawKey.size() > host.size() && rawKey.compare(0, host.size(), host) == 0 && rawKey[host.size()] == '.';
    if (!host.empty() && !equalsNoCase(host, "local") && !prefixed) out << host << ".";
    out << rawKey;
    return out.view();
}

// rawKey without the card's exporter prefix, if it was written with one ("tank.cpu.detail").
std::string_view stripExporterPrefix(const ParamMap &p, std::string_view rawKey) {
    rawKey = trimView(rawKey);
    const std::string_view host =
        trimView(p.contains("node_exporter") ? p.getText("node_exporter") : p.getText("source_host"));
    if (!host.empty() && rawKey.size() > host.size() && rawKey.compare(0, host.size(), host) == 0 &&
        rawKey[host.size()] == '.') {
        rawKey.remove_prefix(host.size() + 1);
    }
    return rawKey;
}

// A disk spec with two or more items ("/+/mnt/data", "sda, sdb"): its name, the items joined by
// '+', appended to out (as parseDiskSum names it). False for one item.
bool appendDiskSumName(std::string_view spec, KeyName &out) {
    const size_t start = out.size();
    int items = 0;
    forEachSplit(spec, "+,", [&](std::string_view item) {
        if (items++ > 0) out << "+";
        out << item;
    });
    if (items >= 2 && out.ok()) return true;
    out.resize(start);
    return false;
}

// A text param that may be present but empty: present wins, else `dflt`.
std::string_view textOr(const ParamMap &p, std::string_view key, std::string_view dflt) {
    return p.contains(key) ? p.getText(key) : dflt;
}

Color colorOr(const ParamMap &p, std::string_view key, Color dflt) {
    return p.contains(key) ? Color::fromHex(p.getText(key), dflt) : dflt;
}

inline Color lerpColor1024(Color a, Color b, int t1024) {
    t1024 = std::clamp(t1024, 0, 1024);
    return Color::rgba(
        static_cast<uint8_t>(a.r + ((b.r - a.r) * t1024 + 512) / 1024),
        static_cast<uint8_t>(a.g + ((b.g - a.g) * t1024 + 512) / 1024),
        static_cast<uint8_t>(a.b + ((b.b - a.b) * t1024 + 512) / 1024));
}

// Pure 32-bit integer thermal gradient (pct10 = pct * 10 in [0..1000]).
// Avoids software-emulated double FPU math on ESP32 / Cortex-M!
Color btopThermalColor10(int pct10) {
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
Color activityRxColor10(int pm) { return btopThermalColor10(pm); }
Color activityTxColor10(int pm) {
    constexpr Color blue    = {0x00, 0xa5, 0xdb, 255, true};
    constexpr Color violet  = {0x8e, 0x5c, 0xf6, 255, true};
    constexpr Color magenta = {0xe8, 0x4f, 0xe0, 255, true};
    constexpr Color pink    = {0xff, 0x3b, 0x8e, 255, true};
    pm = std::clamp(pm, 0, 1000);
    if (pm < 500) return lerpColor1024(blue, violet, (pm * 1024) / 500);
    if (pm < 800) return lerpColor1024(violet, magenta, ((pm - 500) * 1024) / 300);
    return lerpColor1024(magenta, pink, ((pm - 800) * 1024) / 200);
}

// The last `capacity` samples, oldest first, in storage from the page's arena.
template <typename T>
class Ring {
public:
    void init(Arena &arena, size_t capacity) {
        buf_ = arena.array<T>(capacity);
        cap_ = capacity;
        head_ = size_ = 0;
    }
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    void clear() { head_ = size_ = 0; }
    void push(T v) {
        if (cap_ == 0) return;
        buf_[(head_ + size_) % cap_] = v;
        if (size_ < cap_) ++size_;
        else head_ = (head_ + 1) % cap_;
    }
    // Overwrites the newest n samples (fewer if it holds fewer).
    void setLast(size_t n, T v) {
        for (size_t i = size_ - std::min(n, size_); i < size_; ++i) buf_[(head_ + i) % cap_] = v;
    }
    const T &operator[](size_t i) const { return buf_[(head_ + i) % cap_]; }
    const T &back() const { return (*this)[size_ - 1]; }

private:
    T *buf_ = nullptr;
    size_t cap_ = 0, head_ = 0, size_ = 0;
};

// "%.*f" plus unit, without the "-0" printf gives for small negatives that round to zero (-0.3 -> "0°C").
template <size_t N>
void formatFixed(TextBuf<N> &out, double v, int precision, std::string_view unit) {
    char num[48];
    std::snprintf(num, sizeof(num), "%.*f", std::clamp(precision, 0, 6), v);
    const char *p = num;
    if (num[0] == '-' && std::strspn(num + 1, "0.") == std::strlen(num + 1)) ++p;
    out.format("%s%.*s", p, static_cast<int>(unit.size()), unit.data());
}

template <size_t N>
void formatRate(TextBuf<N> &out, double bps) {
    if (bps >= 1024.0 * 1024.0 * 1024.0) out.format("%.1fG", bps / (1024.0 * 1024.0 * 1024.0));
    else if (bps >= 1024.0 * 1024.0) out.format("%.1fM", bps / (1024.0 * 1024.0));
    else if (bps >= 1000.0) out.format("%.0fK", std::max(1.0, bps / 1024.0));
    else out.format("%dB", std::max(0, static_cast<int>(std::llround(bps))));
}

template <size_t N>
void formatQtDateTime(TextBuf<N> &out, std::string_view fmt, const std::tm &tmVal) {
    static const char *kDaysShort[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *kMonthsShort[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };

    size_t len = 0;
    auto append = [&](const char *s, size_t n) {
        n = std::min(n, N - 1 - len);
        std::memcpy(out.s + len, s, n);
        len += n;
    };
    auto appendNum = [&](const char *f, int v) {
        char buf[16];
        const int n = std::snprintf(buf, sizeof(buf), f, v);
        if (n > 0) append(buf, static_cast<size_t>(n));
    };
    size_t i = 0;
    while (i < fmt.size()) {
        auto matchAt = [&](std::string_view tok) {
            if (fmt.compare(i, tok.size(), tok) == 0) {
                i += tok.size();
                return true;
            }
            return false;
        };
        if (matchAt("yyyy")) appendNum("%04d", tmVal.tm_year + 1900);
        else if (matchAt("yy")) appendNum("%02d", (tmVal.tm_year + 1900) % 100);
        else if (matchAt("MMM")) append(kMonthsShort[std::clamp(tmVal.tm_mon, 0, 11)], 3);
        else if (matchAt("MM")) appendNum("%02d", tmVal.tm_mon + 1);
        else if (matchAt("ddd")) append(kDaysShort[std::clamp(tmVal.tm_wday, 0, 6)], 3);
        else if (matchAt("dd")) appendNum("%02d", tmVal.tm_mday);
        else if (matchAt("HH")) appendNum("%02d", tmVal.tm_hour);
        else if (matchAt("mm")) appendNum("%02d", tmVal.tm_min);
        else if (matchAt("ss")) appendNum("%02d", tmVal.tm_sec);
        else append(&fmt[i++], 1);
    }
    out.s[len] = '\0';
}

// text cut to fit maxWidth ("..." appended when cut), copied into the arena.
std::string_view elideInto(Arena &arena, const Framebuffer &fb, const BitmapFont &font, std::string_view text, int maxWidth) {
    bool ellipsis = false;
    const size_t kept = fb.elidedLength(font, text, maxWidth, ellipsis);
    const size_t len = kept + (ellipsis ? 3 : 0);
    char *buf = arena.array<char>(len + 1);
    text.copy(buf, kept);
    if (ellipsis) std::memcpy(buf + kept, "...", 3);
    return std::string_view(buf, len);
}

struct WeatherVisual {
    const char *icon;
    Color tint;
};

WeatherVisual weatherConditionVisual(WeatherCondition c, Color fallbackTint) {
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

WeatherCondition conditionOf(const KeyReader &rd, KeyId conditionKey) {
    return static_cast<WeatherCondition>(static_cast<int>(rd.num(conditionKey, 0.0)));
}

bool isFahrenheit(const KeyReader &rd, KeyId unitKey) {
    static const int kF = haUnitCode("\xC2\xB0" "F");
    return static_cast<int>(rd.num(unitKey, 0.0)) == kF;
}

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

void drawIconTextRow(Framebuffer &fb,
                     const Rect &r,
                     const IconAsset *icon,
                     Color iconTint,
                     const BitmapFont *font,
                     std::string_view text,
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

// True when a new sample arrived: the source's "_seq" moved on (or, without one, the value is there).
bool consumeMetricSample(const KeyReader &rd, KeyId seqKey, KeyId presenceKey, bool &hasSeq, double &lastSeq) {
    if (rd.has(seqKey)) {
        const double seq = rd.num(seqKey, -1.0);
        if (hasSeq && seq == lastSeq) return false;
        lastSeq = seq;
        hasSeq = true;
        return true;
    }
    return presenceKey < 0 || rd.has(presenceKey);
}

// A graph's columns, one per step of its source: a step with no result yet (a late scrape) holds
// the last value in a pending column, and the result that comes later fills the steps it missed.
// Its rates and percentages are averages over the whole time since the previous result, so they
// are right for those columns too.
struct GraphSteps {
    KeyId tickKey = -1;  // the exporter's "_tick": moves on every step frame; none for local sources
    double lastTick = -1.0;
    bool hasTick = false;
    uint32_t pending = 0;  // held columns the next result overwrites

    enum class Step { None, Result, Hold };

    void reset() {
        hasTick = false;
        pending = 0;
    }
    // What this frame adds: a column for a new result (`fresh`), a held one when the source stepped
    // without one. Call it every frame, so it sees each step.
    Step next(const KeyReader &rd, bool fresh, bool hasColumns) {
        bool stepped = false;
        if (tickKey >= 0 && rd.has(tickKey)) {
            const double t = rd.num(tickKey, -1.0);
            stepped = hasTick && t != lastTick;
            lastTick = t;
            hasTick = true;
        }
        if (fresh) return Step::Result;
        return (stepped && hasColumns) ? Step::Hold : Step::None;
    }
    template <typename R, typename T>
    void apply(R &ring, Step s, T value) const {
        if (s == Step::Result) {
            ring.setLast(pending, value);
            ring.push(value);
        } else if (s == Step::Hold && !ring.empty()) {
            ring.push(ring.back());
        }
    }
    void finish(Step s) {
        if (s == Step::Result) pending = 0;
        else if (s == Step::Hold) ++pending;
    }
};

// count tab rects across r into out (none when r is empty); returns how many.
int computePageTabRects(const Rect &r, int count, int gap, Rect *out) {
    if (count <= 0 || r.empty()) return 0;
    const int totalGap = std::max(0, count - 1) * gap;
    const int usable = std::max(count, r.w - totalGap);
    const int baseW = usable / count;
    const int rem = usable % count;
    int x = r.x;
    for (int i = 0; i < count; ++i) {
        const int w = baseW + (i < rem ? 1 : 0);
        out[i] = {x, r.y, w, r.h};
        x += w + gap;
    }
    return count;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Card state: the common part, and one struct per kind with what that kind resolved at build
// time and what it keeps between frames.

struct CardState {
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

namespace {

using Kind = CardState::Kind;

// Placeholder, button, ha_sensor: an icon and a line of text.
struct IconTextCard : CardState {
    using CardState::CardState;
    const IconAsset *icon = nullptr;
    const BitmapFont *font = nullptr;
    int spacing = 3;
    std::string_view label;
};

struct ClockCard : CardState {
    ClockCard() : CardState(Kind::Clock) {}
    std::string_view timeFmt, dateFmt;
    const IconAsset *icon = nullptr;
    const BitmapFont *timeFont = nullptr, *dateFont = nullptr;
    Color timeColor, dateColor;
    uint8_t align = AlignLeft | AlignVCenter;
    TextBuf<64> time, date;
};

struct WeatherCard : CardState {
    WeatherCard() : CardState(Kind::Weather) {}
    KeyId stateKey = -1, tempKey = -1, tempUnitKey = -1, uomKey = -1, conditionKey = -1;
    KeyId condEntityConditionKey = -1;  // "condition_entity": its condition wins
    std::string_view unit;
    bool unitIsCelsius = false;
    int precision = 1;
    int iconSize = 12;
    uint64_t minUpdateMs = 10000;
    const BitmapFont *font = nullptr;
    int spacing = 3;

    uint64_t lastThrottleMs = 0;
    bool hasThrottle = false;
    TextBuf<32> placeholder;  // "--" + unit
    TextBuf<32> text;
    const IconAsset *icon = nullptr;
    Color tint = Color::invalid();
};

struct BtopBarCard : CardState {
    BtopBarCard() : CardState(Kind::BtopBar) {}
    enum class BarStyle { Segments, Solid, Gradient, Rail };

    KeyId valueKey = -1;  // the source, or a disk sum's used_pct; its presence means "has data"
    bool diskSum = false;
    KeyId usedGbKey = -1, totalGbKey = -1;  // disk sum only
    KeyId seqKey = -1;
    KeyId detailKey = -1;
    int detailKind = 0;  // a detail line (DetailLine::kind), formatted from detailInputs
    KeyId detailInputs[3] = {-1, -1, -1};
    std::string_view unit;
    bool unitIsPct = true;
    double maxVal = 100.0;

    std::string_view label;
    const IconAsset *icon = nullptr;
    const BitmapFont *labelFont = nullptr, *detailFont = nullptr;
    bool showGraph = true, showBar = true;
    Color fixedColor = Color::invalid();
    int headerH = 14, gap = 2, barH = 0;
    BarStyle barStyle = BarStyle::Segments;

    Ring<uint16_t> history;  // permille [0..1000]
    GraphSteps steps;
    double lastSeq = -1.0;
    bool hasSeq = false;
    int pct10 = 0;
    TextBuf<48> text;
};

struct ActivityCard : CardState {
    ActivityCard() : CardState(Kind::NetActivity) {}
    enum class Scale { Log, Window, Linear, Other };  // Other: log graph, quarter grid lines

    struct Item {
        KeyId rx = -1, tx = -1, usedGb = -1, totalGb = -1, maxBps = -1, up = -1;
    };
    bool diskMode = false;  // disk_activity: read/write instead of rx/tx
    Item *items = nullptr;
    size_t itemCount = 0;
    KeyId seqKey = -1;
    double fixedMaxBps = 0.0;  // from max_mbps / max_mbs; 0: auto
    bool showUsage = false;

    std::string_view label;
    const IconAsset *icon = nullptr;
    const BitmapFont *rateFont = nullptr, *labelFont = nullptr;
    int fontSize = 12;
    int headerH = 14;
    int bodyY = 0, graphH = 0, textH = 12;
    bool barsStyle = false, graphStyle = true;
    bool headerRatesFit = true;  // both rates, worst case, fit in the header next to the label
    Scale scale = Scale::Log;
    double logMinBps = 1000.0;

    Ring<float> rxHist, txHist;  // raw bytes/s per poll step
    GraphSteps steps;
    double autoPeakBps = 128.0 * 1024.0;
    double scaleMaxBps = 125e6;               // top of the linear/log graph scale
    double barsScaleMaxBps = 128.0 * 1024.0;  // "bars" style: fixed max or decaying auto peak
    double lastSeq = -1.0;
    bool hasSeq = false;
    bool up = false;
    int pct10 = 0;
    int rxPermille = 0, txPermille = 0;
    TextBuf<16> rxRate, txRate;  // "12.3M"
    TextBuf<24> rxText, txText;  // with the direction glyph: "↓12.3M"
    TextBuf<32> extraText;       // disk usage
};

struct SensorDotCard : CardState {
    SensorDotCard() : CardState(Kind::SensorDot) {}
    enum class Overflow { Clip, Scroll, Elide };

    KeyId key = -1;
    int defaultOn = -1;  // the state shown while the key is missing
    Color onColor, offColor, unknownColor;
    int dotSize = 5;
    const BitmapFont *font = nullptr;
    Overflow overflow = Overflow::Clip;
    std::string_view label;
    std::string_view elided;  // Overflow::Elide: the label cut to fit
    int textW = 0, fullW = 0;
    bool hasText = false;

    int scrollOffset = 0;
    int scrollDir = 1;
    Color tint = Color::invalid();

    std::string_view text() const { return overflow == Overflow::Elide ? elided : label; }
};

struct HaSensorCard : IconTextCard {
    HaSensorCard() : IconTextCard(Kind::HaSensor) {}
    KeyId key = -1, uomKey = -1;  // -1: no entity
    std::string_view prefix, unit;
    int precision = 1;
    uint64_t minUpdateMs = 10000;

    uint64_t lastThrottleMs = 0;
    bool hasThrottle = false;
    TextBuf<64> text;
};

// A page switcher's "links": extra tabs after the pages, as "label=action" items separated by
// commas (e.g. "photos=app:photos"). The action runs as a tap action.
struct SwitcherLink {
    std::string_view label;
    std::string_view action;
};

struct PageSwitcherCard : CardState {
    PageSwitcherCard() : CardState(Kind::PageSwitcher) {}
    SwitcherLink *links = nullptr;
    size_t linkCount = 0;
    Rect *tabs = nullptr;  // the pages, then the links
    size_t tabCount = 0;
    std::string_view *titles = nullptr;  // each tab's text, cut to fit
    const NinePatchAsset *activeNp = nullptr, *inactiveNp = nullptr;
    const BitmapFont *activeFont = nullptr, *inactiveFont = nullptr;
    Color activeColor, inactiveColor;
};

struct PipeWireCard : CardState {
    PipeWireCard() : CardState(Kind::PipeWireErrors) {}
    std::string_view outMatch, inMatch;
    std::string_view label, outLabel, inLabel;
    const IconAsset *icon = nullptr;
    const BitmapFont *valFont = nullptr, *boldFont = nullptr;
    Color alertColor, iconColor, labelColor;
    // Without a live PipeWire provider: pw.connected, pw.out.{1m,10m,total}, pw.in.{1m,10m,total}
    KeyId pwKeys[7] = {-1, -1, -1, -1, -1, -1, -1};
    PipeWireErrorCounts counts;
};

// A switcher's links, in the arena.
void parseSwitcherLinks(const ParamMap &p, Arena &arena, PageSwitcherCard &c) {
    auto each = [&](auto &&fn) {
        forEachSplit(p.getText("links"), "+,", [&](std::string_view item) {
            const size_t eq = item.find('=');
            if (eq == std::string_view::npos) return;
            const SwitcherLink link{trimView(item.substr(0, eq)), trimView(item.substr(eq + 1))};
            if (!link.action.empty()) fn(link);
        });
    };
    size_t n = 0;
    each([&](const SwitcherLink &) { ++n; });
    c.links = arena.array<SwitcherLink>(n);
    each([&](const SwitcherLink &l) { c.links[c.linkCount++] = l; });
}

CardState *makeCard(std::string_view type, Arena &arena) {
    auto is = [&](const char *t) { return equalsNoCase(type, t); };
    if (is("clock")) return arena.make<ClockCard>();
    if (is("weather")) return arena.make<WeatherCard>();
    if (is("btop_bar")) return arena.make<BtopBarCard>();
    if (is("net_activity")) return arena.make<ActivityCard>();
    if (is("disk_activity")) {
        auto *c = arena.make<ActivityCard>();
        c->diskMode = true;
        return c;
    }
    if (is("ha_binary") || is("sensor_dot")) return arena.make<SensorDotCard>();
    if (is("ha_sensor")) return arena.make<HaSensorCard>();
    if (is("page_switcher") || is("page_bar")) return arena.make<PageSwitcherCard>();
    if (is("spacer")) return arena.make<CardState>(Kind::Spacer);
    if (is("pipewire_errors")) return arena.make<PipeWireCard>();
    if (is("button")) return arena.make<IconTextCard>(Kind::Button);
    return arena.make<IconTextCard>(Kind::Placeholder);
}

// Everything a card reads from its params, resolved once for its rect; what it keeps comes from
// the arena.
void setupCard(CardState &st, const DashboardConfig &cfg, const Framebuffer &fb, int currentPage,
               const KeyResolver &keys, Arena &arena) {
    const ThemeConfig &theme = cfg.theme;
    const ParamMap &p = st.col->cardParams;
    const Rect &r = st.contentRect;

    switch (st.kind) {
        case Kind::Clock: {
            auto &c = static_cast<ClockCard &>(st);
            c.timeFmt = textOr(p, "time_format", "HH:mm:ss");
            c.dateFmt = textOr(p, "date_format", "ddd dd MMM");
            const std::string_view iconName = p.getText("icon", "clock");
            if (p.getBool("show_icon", true) && !iconName.empty()) c.icon = findIconAsset(iconName, p.getInt("icon_size", 14));
            c.timeFont = findBitmapFont(p.getInt("time_size", std::max(16, theme.fontSize)), true);
            c.dateFont = findBitmapFont(p.getInt("date_size", theme.fontSize), false);
            c.timeColor = colorOr(p, "color", theme.foreground);
            c.dateColor = colorOr(p, "date_color", theme.muted);
            if (p.contains("text_alignment")) c.align = parseAlignment(p.getText("text_alignment"));
            break;
        }

        case Kind::Weather: {
            auto &c = static_cast<WeatherCard &>(st);
            KeyName k("ha.");
            k << p.getText("entity", "weather.home");
            const size_t base = k.size();
            c.stateKey = keys(k.view());
            auto attr = [&](const char *name) {
                k.resize(base);
                k << name;
                return keys(k.view());
            };
            c.tempKey = attr(".temperature");
            c.tempUnitKey = attr(".temperature_unit");
            c.uomKey = attr(".unit_of_measurement");
            c.conditionKey = attr(".condition");
            if (const std::string_view ce = p.getText("condition_entity"); !ce.empty()) {
                KeyName ck("ha.");
                ck << ce << ".condition";
                c.condEntityConditionKey = keys(ck.view());
            }
            c.unit = p.getText("unit", "°C");
            c.unitIsCelsius = c.unit == "°C";
            c.precision = p.getInt("precision", 1);
            c.minUpdateMs = static_cast<uint64_t>(std::max(0, p.getInt("min_update_ms", 10000)));
            const int fontSize = p.getInt("font_size", theme.fontSize);
            c.font = findBitmapFont(fontSize, p.getBool("bold", false));
            c.iconSize = p.getInt("icon_size", fontSize);
            c.spacing = p.getInt("spacing", 3);
            c.icon = findIconAsset("weather", c.iconSize);
            c.placeholder.format("--%.*s", static_cast<int>(c.unit.size()), c.unit.data());
            break;
        }

        case Kind::BtopBar: {
            auto &c = static_cast<BtopBarCard &>(st);
            const std::string_view rawSource = p.getText("source");
            KeyName k;
            // A disk sum ("disk.<a+b>.used_pct"): the provider publishes it under disk.<a+b>.,
            // each filesystem counted once; the detail line shows used/total.
            KeyName sumPrefix("disk.");
            const size_t lastDot = rawSource.find_last_of('.');
            if (rawSource.rfind("disk.", 0) == 0 && lastDot != std::string_view::npos && lastDot > 5 &&
                appendDiskSumName(rawSource.substr(5, lastDot - 5), sumPrefix)) {
                sumPrefix << ".";
                resolveMetricKey(p, sumPrefix.view(), k);
                const size_t base = k.size();
                c.diskSum = true;
                k << "used_pct";
                c.valueKey = keys(k.view());
                k.resize(base);
                k << "used_gb";
                c.usedGbKey = keys(k.view());
                k.resize(base);
                k << "total_gb";
                c.totalGbKey = keys(k.view());
            } else {
                c.valueKey = keys(resolveMetricKey(p, rawSource, k));
            }
            c.seqKey = keys(resolveMetricKey(p, "_seq", k));
            c.steps.tickKey = keys(resolveMetricKey(p, "_tick", k));
            KeyName detailKey;
            resolveMetricKey(p, p.getText("detail_source"), detailKey);
            // A detail line ("cpu.detail") is no key of its own: only its inputs are.
            if (DetailLine line; prepareDetail(detailKey.view(), line)) {
                c.detailKind = line.kind;
                // "temp_exporter": the temperature from another exporter (a slower one, when reading
                // the sensors is what makes a scrape slow); it may change out of step with the rest.
                const std::string_view tempExporter = trimView(p.getText("temp_exporter"));
                DetailLine bare;  // the line without the card's exporter: "cpu." + "temp"
                const bool tempElsewhere = !tempExporter.empty() &&
                                           prepareDetail(stripExporterPrefix(p, p.getText("detail_source")), bare) &&
                                           bare.count == line.count;
                for (int i = 0; i < line.count; ++i) {
                    KeyName in;
                    if (tempElsewhere && line.tail[i] == "temp") in << tempExporter << "." << bare.head[i] << bare.tail[i];
                    else in << line.head[i] << line.tail[i];
                    c.detailInputs[i] = keys(in.view());
                }
            } else {
                c.detailKey = keys(detailKey.view());
            }
            c.unit = p.getText("unit", "%");
            c.unitIsPct = c.unit == "%";
            c.maxVal = std::max(0.001, p.getDouble("max_value", 100.0));

            c.label = p.getText("label", rawSource);
            const std::string_view iconName = p.getText("icon");
            if (!iconName.empty()) c.icon = findIconAsset(iconName, 12);
            c.showGraph = p.getBool("show_graph", true);
            c.showBar = p.getBool("show_bar", true);
            const int fontSize = std::max(6, p.getInt("font_size", theme.fontSize));
            c.labelFont = findBitmapFont(fontSize, true);
            c.detailFont = findBitmapFont(fontSize, false);
            c.fixedColor = colorOr(p, "color", Color::invalid());
            const bool compact = (r.h < 24);
            c.headerH = compact ? fontSize : std::max(14, fontSize + 2);
            c.gap = compact ? 1 : 2;
            const int autoBarH = (r.h < 22) ? std::max(3, r.h - c.headerH - c.gap) : 7;
            const int defaultBarH = theme.barHeight > 0 ? theme.barHeight : autoBarH;
            c.barH = c.showBar ? std::clamp(p.getInt("bar_height", defaultBarH), 2, 16) : 0;
            const std::string_view style = p.getText("bar_style", theme.barStyle);
            c.barStyle = equalsNoCase(style, "solid")      ? BtopBarCard::BarStyle::Solid
                         : equalsNoCase(style, "gradient") ? BtopBarCard::BarStyle::Gradient
                         : equalsNoCase(style, "rail")     ? BtopBarCard::BarStyle::Rail
                                                      : BtopBarCard::BarStyle::Segments;
            c.history.init(arena, 64);
            break;
        }

        case Kind::NetActivity: {
            auto &c = static_cast<ActivityCard &>(st);
            // disk_activity reuses this card: read plays rx, write plays tx.
            // Both "iface" and "disk" accept "+" or "," separated lists (e.g. "wlan0+enp0s31f6", "/+/mnt/data").
            // A disk list is one key: the provider sums it ("disk./+/mnt/data."), each disk once.
            const std::string_view rawSpec = c.diskMode ? p.getText("disk", "auto") : p.getText("iface", "eth0");
            auto addItem = [&](std::string_view item) {
                KeyName raw(c.diskMode ? "disk." : "net.");
                raw << item << ".";
                KeyName k;
                resolveMetricKey(p, raw.view(), k);
                const size_t base = k.size();
                auto key = [&](const char *name) {
                    k.resize(base);
                    k << name;
                    return keys(k.view());
                };
                ActivityCard::Item &it = c.items[c.itemCount++];
                it.rx = key(c.diskMode ? "rd_bps" : "rx_bps");
                it.tx = key(c.diskMode ? "wr_bps" : "tx_bps");
                if (c.diskMode) {
                    it.usedGb = key("used_gb");
                    it.totalGb = key("total_gb");
                    it.maxBps = key("max_bps");
                } else {
                    it.up = key("up");
                }
            };
            KeyName sumName;
            if (c.diskMode && appendDiskSumName(rawSpec, sumName)) {
                c.items = arena.array<ActivityCard::Item>(1);
                addItem(sumName.view());
            } else {
                size_t n = 0;
                forEachSplit(rawSpec, "+,", [&](std::string_view) { ++n; });
                c.items = arena.array<ActivityCard::Item>(std::max<size_t>(1, n));
                forEachSplit(rawSpec, "+,", addItem);
                if (n == 0) addItem(c.diskMode ? "auto" : "eth0");
            }
            KeyName seq;
            c.seqKey = keys(resolveMetricKey(p, "_seq", seq));
            c.steps.tickKey = keys(resolveMetricKey(p, "_tick", seq));
            // Scale top: net "max_mbps" is Mbit/s; disk "max_mbs" is MB/s, else the provider's
            // per-device hint (HDD / SATA SSD / NVMe), else 1 Gbit/s.
            if (c.diskMode) {
                const double maxMBs = p.getDouble("max_mbs", 0.0);
                c.fixedMaxBps = maxMBs > 0.0 ? maxMBs * 1e6 : 0.0;
            } else {
                const double maxMbps = p.getDouble("max_mbps", 0.0);
                c.fixedMaxBps = maxMbps > 0.0 ? maxMbps * 1e6 / 8.0 : 0.0;
            }
            c.showUsage = c.diskMode && p.getBool("show_usage", false);

            c.label = p.getText("label", c.diskMode ? p.getText("disk") : p.getText("iface", "eth0"));
            const std::string_view iconName = p.getText("icon", c.diskMode ? "" : "lan");
            if (!iconName.empty()) c.icon = findIconAsset(iconName, 12);
            c.fontSize = std::max(6, p.getInt("font_size", theme.fontSize));
            const bool compactH = (r.h < 28);
            c.headerH = compactH ? c.fontSize : std::max(14, c.fontSize + 2);
            c.rateFont = findBitmapFont(c.fontSize, false);
            c.labelFont = findBitmapFont(c.fontSize, true);
            c.barsStyle = equalsNoCase(p.getText("style", "graph"), "bars");
            c.bodyY = r.y + c.headerH + (compactH ? 1 : 2);
            c.graphH = r.bottom() - c.bodyY + 1;
            c.textH = c.rateFont ? std::max(c.rateFont->lineHeight, c.fontSize) : c.fontSize;
            c.graphStyle = !c.barsStyle && c.graphH >= 12;
            if (c.rateFont) {
                const int iconW = c.icon ? c.icon->size + 4 : 0;
                const int lblW = c.labelFont ? fb.measureText(*c.labelFont, c.label) : 0;
                // Worst-case 6-char rate width ("↓99.9M") so rates never jump between header and graph.
                const int worstRateW = fb.measureText(*c.rateFont, "↓99.9M");
                const int rightPad = c.diskMode ? 0 : 11;
                c.headerRatesFit = iconW + lblW + 4 + worstRateW + 4 + worstRateW + rightPad <= r.w;
            }
            const std::string_view scale = p.getText("scale", "log");
            c.scale = equalsNoCase(scale, "log")      ? ActivityCard::Scale::Log
                      : equalsNoCase(scale, "window") ? ActivityCard::Scale::Window
                      : equalsNoCase(scale, "linear") ? ActivityCard::Scale::Linear
                                                 : ActivityCard::Scale::Other;
            c.logMinBps = std::max(1.0, p.getDouble("log_min_bps", c.diskMode ? 4096.0 : 1000.0));
            // One graph column per poll; keep exactly as many samples as fit across the card.
            const size_t cap = static_cast<size_t>(std::max(16, r.w / 3 + 1));
            c.rxHist.init(arena, cap);
            c.txHist.init(arena, cap);
            break;
        }

        case Kind::SensorDot: {
            auto &c = static_cast<SensorDotCard &>(st);
            const std::string_view entity = p.getText("entity");
            KeyName k;
            if (resolveMetricKey(p, p.getText("source"), k).empty() && !entity.empty()) k << "ha." << entity;
            c.key = keys(k.view());
            const std::string_view defaultState = p.getText("default_state", "unknown");
            if (equalsNoCase(defaultState, "on") || equalsNoCase(defaultState, "true") || defaultState == "1") c.defaultOn = 1;
            else if (equalsNoCase(defaultState, "off") || equalsNoCase(defaultState, "false") || defaultState == "0") c.defaultOn = 0;
            c.onColor = colorOr(p, "on_color", Color::rgba(0x34, 0xc7, 0x59));
            c.offColor = colorOr(p, "off_color", Color::rgba(0xff, 0x3b, 0x30));
            c.unknownColor = colorOr(p, "unknown_color", Color::rgba(0xff, 0x9f, 0x0a));
            c.dotSize = std::clamp(p.getInt("dot_size", 5), 4, 12);
            c.font = findBitmapFont(std::clamp(p.getInt("font_size", theme.fontSize), 6, 24), false);
            const std::string_view overflow = p.getText("overflow", "clip");
            c.overflow = equalsNoCase(overflow, "scroll") ? SensorDotCard::Overflow::Scroll
                         : equalsNoCase(overflow, "clip") ? SensorDotCard::Overflow::Clip
                                                     : SensorDotCard::Overflow::Elide;
            c.label = p.getText("label", entity);
            const int textX = r.x + c.dotSize + 2;
            c.textW = std::max(0, r.right() - textX + 1);
            c.hasText = c.textW > 0 && c.font;
            if (c.hasText) {
                if (c.overflow == SensorDotCard::Overflow::Scroll) c.fullW = fb.measureText(*c.font, c.label);
                else if (c.overflow == SensorDotCard::Overflow::Elide) c.elided = elideInto(arena, fb, *c.font, c.label, c.textW);
            }
            break;
        }

        case Kind::HaSensor: {
            auto &c = static_cast<HaSensorCard &>(st);
            const std::string_view entity = p.getText("entity");
            if (!entity.empty()) {
                KeyName k("ha.");
                k << entity;
                c.key = keys(k.view());
                k << ".unit_of_measurement";
                c.uomKey = keys(k.view());
            }
            c.prefix = p.getText("prefix");
            c.unit = p.getText("unit");
            c.precision = p.getInt("precision", 1);
            c.minUpdateMs = static_cast<uint64_t>(std::max(0, p.getInt("min_update_ms", 10000)));
            c.icon = findIconAsset(p.getText("icon", "home"), p.getInt("icon_size", 12));
            c.font = findBitmapFont(p.getInt("font_size", theme.fontSize), p.getBool("bold", false));
            c.spacing = p.getInt("spacing", 3);
            break;
        }

        case Kind::Placeholder: {
            auto &c = static_cast<IconTextCard &>(st);
            c.label = p.getText("label", st.col->cardType);
            const std::string_view iconName = p.getText("icon");
            const int fontSize = p.getInt("font_size", theme.fontSize);
            if (p.getBool("show_icon", true) && !iconName.empty()) c.icon = findIconAsset(iconName, p.getInt("icon_size", fontSize));
            c.font = findBitmapFont(fontSize, p.getBool("bold", true));
            c.spacing = p.getInt("spacing", 3);
            break;
        }

        case Kind::Button: {
            // A tap target (see "tap_action"): an icon, centred, with an optional label.
            auto &c = static_cast<IconTextCard &>(st);
            c.label = p.getText("label");
            c.icon = findIconAsset(p.getText("icon", "back"), p.getInt("icon_size", 12));
            c.font = findBitmapFont(p.getInt("font_size", theme.fontSize), p.getBool("bold", false));
            c.spacing = p.getInt("spacing", 3);
            break;
        }

        case Kind::PageSwitcher: {
            auto &c = static_cast<PageSwitcherCard &>(st);
            parseSwitcherLinks(p, arena, c);
            const int n = static_cast<int>(cfg.pages.size());
            const int gap = std::max(0, p.getInt("gap", 4));
            const int tabs = n + static_cast<int>(c.linkCount);
            c.tabs = arena.array<Rect>(static_cast<size_t>(std::max(0, tabs)));
            c.tabCount = static_cast<size_t>(computePageTabRects(r, tabs, gap, c.tabs));
            const int fontSize = std::clamp(p.getInt("font_size", std::min(12, theme.fontSize)), 6, 24);
            c.activeFont = findBitmapFont(fontSize, true);
            c.inactiveFont = findBitmapFont(fontSize, false);
            const std::string_view activeNp = p.getText("active_ninepatch", ":/dashboard/frames/accent.9.png");
            const std::string_view inactiveNp = p.getText("inactive_ninepatch", ":/dashboard/frames/compact.9.png");
            if (!equalsNoCase(activeNp, "none")) c.activeNp = findNinePatchAsset(activeNp);
            if (!equalsNoCase(inactiveNp, "none")) c.inactiveNp = findNinePatchAsset(inactiveNp);
            c.activeColor = colorOr(p, "active_color", theme.foreground);
            c.inactiveColor = colorOr(p, "inactive_color", theme.muted);

            const bool showIndex = p.getBool("show_index", false);
            c.titles = arena.array<std::string_view>(c.tabCount);
            for (size_t i = 0; i < c.tabCount; ++i) {
                const bool isPage = i < static_cast<size_t>(n);
                const BitmapFont *fnt = (isPage && static_cast<int>(i) == currentPage) ? c.activeFont : c.inactiveFont;
                if (!fnt) continue;
                KeyName title;
                if (isPage) {
                    char num[16];
                    std::snprintf(num, sizeof(num), "%zu", i + 1);
                    if (showIndex) title << num << " ";
                    title << (cfg.pages[i].name.empty() ? std::string_view(num) : cfg.pages[i].name);
                } else {
                    title << c.links[i - static_cast<size_t>(n)].label;
                }
                c.titles[i] = elideInto(arena, fb, *fnt, title.view(), std::max(0, c.tabs[i].w - 6));
            }
            break;
        }

        case Kind::PipeWireErrors: {
            auto &c = static_cast<PipeWireCard &>(st);
            c.outMatch = p.getText("out_match", "alsa_output.");
            c.inMatch = p.getText("in_match", "alsa_input.");
            static const char *const kPwKeys[7] = {"pw.connected", "pw.out.1m", "pw.out.10m", "pw.out.total",
                                                   "pw.in.1m", "pw.in.10m", "pw.in.total"};
            for (int i = 0; i < 7; ++i) c.pwKeys[i] = keys(kPwKeys[i]);
            const int defaultFontSize = (!p.contains("font_size") && (r.h < 28 || r.w < 126)) ? 12 : theme.fontSize;
            const int fontSize = std::clamp(p.getInt("font_size", defaultFontSize), 6, 24);
            const int iconSize = std::clamp(p.getInt("icon_size", fontSize), 8, 24);
            const std::string_view iconName = p.getText("icon", "speaker");
            if (!iconName.empty()) c.icon = findIconAsset(iconName, iconSize);
            c.label = p.getText("label", "ERR");
            c.outLabel = p.getText("out_label", "OUT:");
            c.inLabel = p.getText("in_label", "IN:");
            c.alertColor = colorOr(p, "alert_color", Color::rgba(0xff, 0x3b, 0x30));
            c.iconColor = colorOr(p, "icon_color", theme.accent);
            c.labelColor = colorOr(p, "label_color", theme.foreground);
            c.valFont = findBitmapFont(fontSize, false);
            c.boldFont = findBitmapFont(fontSize, true);
            break;
        }

        case Kind::Spacer:
            break;
    }
}

}  // namespace

DashboardView::DashboardView(int width, int height, PixelFormat format, int stripHeight)
    : fb_(width, height, format, stripHeight) {}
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
        if (st->kind == Kind::PageSwitcher) return true;
    }
    return false;
}

int DashboardView::hitTestPageSwitcher(int x, int y) const {
    const int n = static_cast<int>(config().pages.size());
    if (n <= 0) return -1;
    for (const CardState *st : cards()) {
        if (st->kind != Kind::PageSwitcher || !st->col) continue;
        const Rect &r = st->contentRect;
        if (x < r.x || x > r.right() || y < r.y || y > r.bottom()) continue;
        const auto &c = static_cast<const PageSwitcherCard &>(*st);
        for (int i = 0; i < n && i < static_cast<int>(c.tabCount); ++i) {
            if (x >= c.tabs[i].x && x <= c.tabs[i].right()) return i;
        }
    }
    return -1;
}

std::string_view DashboardView::hitTestPageSwitcherLink(int x, int y) const {
    const size_t n = config().pages.size();
    for (const CardState *st : cards()) {
        if (st->kind != Kind::PageSwitcher || !st->col) continue;
        const Rect &r = st->contentRect;
        if (x < r.x || x > r.right() || y < r.y || y > r.bottom()) continue;
        const auto &c = static_cast<const PageSwitcherCard &>(*st);
        for (size_t i = 0; i < c.linkCount && n + i < c.tabCount; ++i) {
            const Rect &tr = c.tabs[n + i];
            if (x >= tr.x && x <= tr.right()) return c.links[i].action;
        }
    }
    return {};
}

std::string_view DashboardView::hitTestTapAction(int x, int y) const {
    for (const CardState *st : cards()) {
        if (!st->col) continue;
        const Rect &r = st->frameRect;
        if (x < r.x || x > r.right() || y < r.y || y > r.bottom()) continue;
        return st->col->cardParams.getText("tap_action");
    }
    return {};
}

bool DashboardView::hitTestPipeWireErrors(int x, int y, std::string_view &outMatch, std::string_view &inMatch) const {
    for (const CardState *st : cards()) {
        if (st->kind != Kind::PipeWireErrors || !st->col) continue;
        const Rect &r = st->frameRect;
        if (x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom()) {
            const auto &c = static_cast<const PipeWireCard &>(*st);
            outMatch = c.outMatch;
            inMatch = c.inMatch;
            return true;
        }
    }
    return false;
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

            setupCard(*st, cfg, fb_, pageIndex, keys, arena_);
            cards_[cardCount_++] = st;
            curX += cellW + row.gap;
        }
        curY += rowH + rowGap;
    }
}

void DashboardView::prepareFrame(const Snapshot &snapshot, uint64_t nowMs, std::time_t nowWallSec) {
    if (nowWallSec == 0) nowWallSec = std::time(nullptr);
    localtime_r(&nowWallSec, &frameTm_);

    const ThemeConfig &theme = config().theme;
    const KeyReader rd{snapshot, keys_.get(), snapshot.keyTable() == keys_.get()};

    for (CardState *stPtr : cards()) {
        CardState &st = *stPtr;
        const Rect &r = st.contentRect;
        if (r.empty() || !st.col || st.kind == Kind::Spacer) continue;

        switch (st.kind) {
            case Kind::Clock: {
                auto &c = static_cast<ClockCard &>(st);
                formatQtDateTime(c.time, c.timeFmt, frameTm_);
                formatQtDateTime(c.date, c.dateFmt, frameTm_);
                break;
            }

            case Kind::Weather: {
                auto &c = static_cast<WeatherCard &>(st);
                if (c.hasThrottle && c.minUpdateMs != 0 && (nowMs - c.lastThrottleMs) < c.minUpdateMs) break;
                c.text.set(c.placeholder.view());
                WeatherCondition cond = WeatherCondition::None;
                bool hasEntityData = false;
                if (rd.has(c.tempKey)) {
                    hasEntityData = true;
                    bool ok = false;
                    double temp = rd.num(c.tempKey, 0.0, &ok);
                    if (ok) {
                        if (c.unitIsCelsius && isFahrenheit(rd, c.tempUnitKey)) temp = (temp - 32.0) * 5.0 / 9.0;
                        formatFixed(c.text, temp, c.precision, c.unit);
                    }
                    cond = conditionOf(rd, c.conditionKey);
                } else if (rd.has(c.stateKey)) {
                    hasEntityData = true;
                    bool ok = false;
                    double val = rd.num(c.stateKey, 0.0, &ok);
                    if (ok) {
                        if (c.unitIsCelsius && isFahrenheit(rd, c.uomKey)) val = (val - 32.0) * 5.0 / 9.0;
                        formatFixed(c.text, val, c.precision, c.unit);
                    }
                }
                if (c.condEntityConditionKey >= 0) cond = conditionOf(rd, c.condEntityConditionKey);
                const WeatherVisual vis = weatherConditionVisual(cond, theme.accent);
                c.icon = findIconAsset(vis.icon, c.iconSize);
                c.tint = vis.tint;
                if (hasEntityData) {
                    c.lastThrottleMs = nowMs;
                    c.hasThrottle = true;
                }
                break;
            }

            case Kind::BtopBar: {
                if (r.w < 16 || r.h < 14) break;
                auto &c = static_cast<BtopBarCard &>(st);
                const double raw = rd.num(c.valueKey, 0.0);
                TextBuf<32> synthDetail;
                if (c.diskSum) {
                    const double totalGb = rd.num(c.totalGbKey, 0.0);
                    if (totalGb > 0.0) formatCapacityGiB(synthDetail.s, sizeof(synthDetail.s), rd.num(c.usedGbKey, 0.0), totalGb);
                }

                // No value at all (provider not up yet, or its data was dropped as stale): show "--"
                // and an empty graph rather than a plausible-looking 0%.
                if (c.valueKey >= 0 && !rd.has(c.valueKey) && synthDetail.empty()) {
                    c.pct10 = 0;
                    c.text.set("--");
                    c.history.clear();
                    c.hasSeq = false;
                    c.steps.reset();
                    break;
                }

                const double pct = std::clamp((raw / c.maxVal) * 100.0, 0.0, 100.0);
                const int pct10 = std::clamp(static_cast<int>(pct * 10.0 + 0.5), 0, 1000);
                c.pct10 = pct10;
                const SnapshotValue *inputs[3] = {rd.find(c.detailInputs[0]), rd.find(c.detailInputs[1]),
                                                  rd.find(c.detailInputs[2])};
                if (c.detailKind != 0 && formatDetailValues(c.detailKind, inputs, c.text.s, sizeof(c.text.s))) {
                    // a detail line
                } else if (const SnapshotValue *dv = rd.find(c.detailKey)) {
                    // Any other key: its value as is.
                    if (dv->type == SnapshotValue::Type::Double) c.text.format("%.6g", dv->dVal);
                    else if (dv->type == SnapshotValue::Type::Bool) c.text.set(dv->bVal ? "true" : "false");
                    else c.text.clear();
                } else if (!synthDetail.empty()) {
                    c.text.set(synthDetail.view());
                } else if (c.unitIsPct) {
                    c.text.format("%d%%", (pct10 + 5) / 10);
                } else {
                    formatFixed(c.text, raw, 1, c.unit);
                }
                const bool fresh = consumeMetricSample(rd, c.seqKey, c.valueKey, c.hasSeq, c.lastSeq);
                const GraphSteps::Step step = c.steps.next(rd, fresh, !c.history.empty());
                c.steps.apply(c.history, step, static_cast<uint16_t>(pct10));
                c.steps.finish(step);
                break;
            }

            case Kind::NetActivity: {
                if (r.w < 40 || r.h < 22) break;
                auto &c = static_cast<ActivityCard &>(st);
                double rxBps = 0.0, txBps = 0.0, autoMaxBps = 0.0;
                double sumUsedGb = 0.0, sumTotalGb = 0.0;
                bool anyUp = false;
                for (const ActivityCard::Item &item : Span<ActivityCard::Item>(c.items, c.itemCount)) {
                    if (c.diskMode) {
                        sumUsedGb += rd.num(item.usedGb, 0.0);
                        sumTotalGb += rd.num(item.totalGb, 0.0);
                        autoMaxBps = std::max(autoMaxBps, rd.num(item.maxBps, 0.0));
                    } else {
                        anyUp = anyUp || rd.flag(item.up, false);
                    }
                    rxBps += rd.num(item.rx, 0.0);
                    txBps += rd.num(item.tx, 0.0);
                }

                const double maxBps = c.fixedMaxBps > 0.0 ? c.fixedMaxBps : (c.diskMode ? autoMaxBps : 0.0);
                c.scaleMaxBps = (maxBps > 0.0) ? maxBps : 125e6;
                c.up = c.diskMode || anyUp;
                const char *rxGlyph = c.diskMode ? "R" : "↓";
                const char *txGlyph = c.diskMode ? "W" : "↑";
                const KeyId firstRxKey = c.items[0].rx;
                if (!rd.has(firstRxKey)) {
                    // No data (not polled yet, or dropped as stale): "--" and empty graphs.
                    c.rxRate.set("--");
                    c.txRate.set("--");
                    c.rxText.format("%s--", rxGlyph);
                    c.txText.format("%s--", txGlyph);
                    c.extraText.clear();
                    c.rxPermille = 0;
                    c.txPermille = 0;
                    c.rxHist.clear();
                    c.txHist.clear();
                    c.hasSeq = false;
                    c.steps.reset();
                    break;
                }
                formatRate(c.rxRate, rxBps);
                formatRate(c.txRate, txBps);
                c.rxText.format("%s%s", rxGlyph, c.rxRate.s);
                c.txText.format("%s%s", txGlyph, c.txRate.s);
                if (c.showUsage && sumTotalGb > 0.0) {
                    const double usedPct = std::clamp((100.0 * sumUsedGb) / sumTotalGb, 0.0, 100.0);
                    c.pct10 = std::clamp(static_cast<int>(usedPct * 10.0 + 0.5), 0, 1000);
                    formatCapacityGiB(c.extraText.s, sizeof(c.extraText.s), sumUsedGb, sumTotalGb);
                } else {
                    c.extraText.clear();
                }
                const bool fresh = consumeMetricSample(rd, c.seqKey, firstRxKey, c.hasSeq, c.lastSeq);
                if (fresh) {
                    const double curMax = std::max(rxBps, txBps);
                    c.autoPeakBps = std::max(128.0 * 1024.0, std::max(curMax, c.autoPeakBps * 0.92));
                }
                const GraphSteps::Step step = c.steps.next(rd, fresh, !c.rxHist.empty());
                c.steps.apply(c.rxHist, step, static_cast<float>(std::max(0.0, rxBps)));
                c.steps.apply(c.txHist, step, static_cast<float>(std::max(0.0, txBps)));
                c.steps.finish(step);
                const double scaleMax = (maxBps > 0.0) ? maxBps : c.autoPeakBps;
                c.barsScaleMaxBps = scaleMax;
                c.rxPermille = std::clamp(static_cast<int>((rxBps / scaleMax) * 1000.0 + 0.5), 0, 1000);
                c.txPermille = std::clamp(static_cast<int>((txBps / scaleMax) * 1000.0 + 0.5), 0, 1000);
                break;
            }

            case Kind::SensorDot: {
                if (r.w < 10 || r.h < 8) break;
                auto &c = static_cast<SensorDotCard &>(st);
                // On: true or 1; off: false or 0; anything else (an empty value: unavailable) is unknown.
                int on = -1;
                if (const SnapshotValue *v = rd.find(c.key)) {
                    if (v->type == SnapshotValue::Type::Bool) on = v->bVal ? 1 : 0;
                    else if (v->type == SnapshotValue::Type::Double && (v->dVal == 1.0 || v->dVal == 0.0)) on = v->dVal == 1.0 ? 1 : 0;
                } else {
                    on = c.defaultOn;
                }
                c.tint = on == 1 ? c.onColor : (on == 0 ? c.offColor : c.unknownColor);

                if (c.hasText && c.overflow == SensorDotCard::Overflow::Scroll) {
                    if (c.fullW > c.textW) {
                        const int maxOff = c.fullW - c.textW;
                        c.scrollOffset += c.scrollDir * 4;
                        if (c.scrollOffset >= maxOff) { c.scrollOffset = maxOff; c.scrollDir = -1; }
                        else if (c.scrollOffset <= 0) { c.scrollOffset = 0; c.scrollDir = 1; }
                    } else {
                        c.scrollOffset = 0;
                    }
                }
                break;
            }

            case Kind::HaSensor: {
                auto &c = static_cast<HaSensorCard &>(st);
                if (c.hasThrottle && c.minUpdateMs != 0 && (nowMs - c.lastThrottleMs) < c.minUpdateMs) break;
                TextBuf<48> val;
                val.set("--");
                bool hasEntityData = false;
                if (const SnapshotValue *v = rd.find(c.key)) {
                    hasEntityData = true;
                    if (v->type == SnapshotValue::Type::Double) {
                        const std::string_view u = c.unit.empty()
                            ? std::string_view(haUnitText(static_cast<int>(rd.num(c.uomKey, 0.0))))
                            : c.unit;
                        formatFixed(val, v->dVal, c.precision, u);
                    } else if (v->type == SnapshotValue::Type::Bool) {
                        val.set(v->bVal ? "on" : "off");
                    }
                }
                if (c.prefix.empty()) c.text.set(val.view());
                else c.text.format("%.*s %s", static_cast<int>(c.prefix.size()), c.prefix.data(), val.s);
                if (hasEntityData) {
                    c.lastThrottleMs = nowMs;
                    c.hasThrottle = true;
                }
                break;
            }

            case Kind::PipeWireErrors: {
                auto &c = static_cast<PipeWireCard &>(st);
                if (pipeWire_) {
                    c.counts = pipeWire_->queryErrors(c.outMatch, c.inMatch);
                } else {
                    PipeWireErrorCounts n;
                    auto count = [&](int i) { return static_cast<uint32_t>(std::max(0.0, rd.num(c.pwKeys[i], 0.0))); };
                    n.connected = rd.flag(c.pwKeys[0], false);
                    n.out1m = count(1);
                    n.out10m = count(2);
                    n.outTotal = count(3);
                    n.in1m = count(4);
                    n.in10m = count(5);
                    n.inTotal = count(6);
                    c.counts = n;
                }
                break;
            }

            case Kind::Placeholder:
            case Kind::PageSwitcher:
            case Kind::Spacer:
            case Kind::Button:
                break;
        }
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
    const ThemeConfig &theme = cfg.theme;

    for (CardState *stPtr : cards()) {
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
        if (r.empty() || st.kind == Kind::Spacer) continue;

        fb_.setClip(r);
        if (fb_.clip().empty()) continue;

        switch (st.kind) {
            case Kind::Clock: {
                const auto &c = static_cast<const ClockCard &>(st);
                int x = r.x;
                if (c.icon) {
                    fb_.drawIcon(x, r.y + (r.h - c.icon->size) / 2, *c.icon, theme.accent);
                    x += c.icon->size + 4;
                }
                const Rect textBox{x, r.y, std::max(0, r.x + r.w - x), r.h};
                const BitmapFont *tf = !c.time.empty() ? c.timeFont : nullptr;
                const BitmapFont *df = !c.date.empty() ? c.dateFont : nullptr;
                if (tf && df) {
                    const int totalH = tf->lineHeight + df->lineHeight;
                    const int y0 = textBox.y + (textBox.h - totalH) / 2;
                    if (stripY1 > y0 && stripY0 < y0 + tf->lineHeight) {
                        fb_.drawText({textBox.x, y0, textBox.w, tf->lineHeight}, *tf, c.time.view(), c.timeColor, c.align);
                    }
                    if (stripY1 > y0 + tf->lineHeight && stripY0 < y0 + totalH) {
                        fb_.drawText({textBox.x, y0 + tf->lineHeight, textBox.w, df->lineHeight}, *df, c.date.view(), c.dateColor, c.align);
                    }
                } else if (tf) {
                    fb_.drawText(textBox, *tf, c.time.view(), c.timeColor, c.align);
                } else if (df) {
                    fb_.drawText(textBox, *df, c.date.view(), c.dateColor, c.align);
                }
                break;
            }

            case Kind::Weather: {
                const auto &c = static_cast<const WeatherCard &>(st);
                drawIconTextRow(fb_, r, c.icon, c.tint.valid ? c.tint : theme.accent, c.font,
                                c.text.empty() ? c.placeholder.view() : c.text.view(), theme.foreground, c.spacing);
                break;
            }

            case Kind::BtopBar: {
                if (r.w < 16 || r.h < 14) break;
                const auto &c = static_cast<const BtopBarCard &>(st);
                const int pct10 = c.pct10;
                const std::string_view detail = c.text.view();
                const int headerH = c.headerH, gap = c.gap, barH = c.barH;
                const Color fixedColor = c.fixedColor;

                if (stripY1 > r.y && stripY0 < r.y + headerH) {
                    int x = r.x;
                    if (c.icon) {
                        fb_.drawIcon(x, r.y + (headerH - c.icon->size) / 2, *c.icon, theme.accent);
                        x += c.icon->size + 4;
                    }
                    const int detailW = c.detailFont ? fb_.measureText(*c.detailFont, detail) : 0;
                    if (c.detailFont) {
                        fb_.drawText({r.right() - detailW, r.y, detailW + 1, headerH},
                                     *c.detailFont, detail, btopThermalColor10(pct10), AlignRight | AlignVCenter);
                    }
                    if (c.labelFont) {
                        const int availLabelW = std::max(0, r.right() - detailW - 4 - x);
                        const Rect labelRect{x, r.y, availLabelW, headerH};
                        fb_.setClip(labelRect);
                        fb_.drawText(labelRect, *c.labelFont, c.label, theme.foreground, AlignLeft | AlignVCenter);
                        fb_.setClip(r);
                    }
                }

                const int yTop = r.y + headerH + gap;
                const int graphH = r.bottom() - yTop - (c.showBar ? (barH + gap) : 0);
                if (c.showGraph && graphH >= 6 && stripY1 > yTop && stripY0 < yTop + graphH) {
                    const Rect graphRect{r.x, yTop, r.w, graphH};
                    fb_.fillRect(graphRect, Color::rgba(10, 15, 22, 160));

                    const int colW = 2, colStep = 3;
                    const int maxCols = std::max(1, graphRect.w / colStep);
                    const int histSize = static_cast<int>(c.history.size());
                    const int startIdx = std::max(0, histSize - maxCols);

                    int gx = graphRect.right() - ((histSize - startIdx) * colStep) + 1;
                    if (gx < graphRect.x) gx = graphRect.x;
                    for (int i = startIdx; i < histSize; ++i) {
                        const int val10 = static_cast<int>(c.history[static_cast<size_t>(i)]);
                        int h = (val10 * graphRect.h + 500) / 1000;
                        if (val10 >= 5 && h == 0) h = 1;
                        if (h > 0) {
                            const int barTop = graphRect.bottom() - h + 1;
                            if (stripY1 > barTop) {
                                const Color col = fixedColor.valid ? fixedColor : btopThermalColor10(val10);
                                fb_.fillRect({gx, barTop, colW, h}, col);
                            }
                        }
                        gx += colStep;
                    }
                }

                if (c.showBar) {
                    const int barY = r.bottom() - barH + 1;
                    if (stripY1 > barY && stripY0 < barY + barH) {
                        const Color track = Color::rgba(30, 41, 54);
                        const int fillW = (pct10 * r.w + 500) / 1000;
                        switch (c.barStyle) {
                            case BtopBarCard::BarStyle::Solid: {
                                // One continuous fill in the colour of the current value.
                                const Color col = fixedColor.valid ? fixedColor : btopThermalColor10(pct10);
                                fb_.fillRect({r.x, barY, r.w, barH}, track);
                                if (fillW > 0) fb_.fillRect({r.x, barY, fillW, barH}, col);
                                break;
                            }
                            case BtopBarCard::BarStyle::Gradient:
                                // Continuous fill; each column takes the colour of its position on the scale.
                                fb_.fillRect({r.x, barY, r.w, barH}, track);
                                for (int i = 0; i < fillW; ++i) {
                                    const Color col = fixedColor.valid
                                                          ? fixedColor
                                                          : btopThermalColor10(((i + 1) * 1000) / std::max(1, r.w));
                                    fb_.fillRect({r.x + i, barY, 1, barH}, col);
                                }
                                break;
                            case BtopBarCard::BarStyle::Rail: {
                                // A 1 px rail across the width, the filled part drawn full height on top.
                                const Color col = fixedColor.valid ? fixedColor : btopThermalColor10(pct10);
                                fb_.fillRect({r.x, barY + (barH - 1) / 2, r.w, 1}, track);
                                if (fillW > 0) fb_.fillRect({r.x, barY, fillW, barH}, col);
                                break;
                            }
                            case BtopBarCard::BarStyle::Segments: {
                                // btop-style blocks coloured by position.
                                const int segW = 3, segStep = 4;
                                const int segCount = std::max(1, r.w / segStep);
                                const int litCount = (pct10 * segCount + 500) / 1000;
                                for (int i = 0; i < segCount; ++i) {
                                    const int sx = r.x + i * segStep;
                                    const int segPct10 = ((i + 1) * 1000) / segCount;
                                    const Color col = (i < litCount)
                                                          ? (fixedColor.valid ? fixedColor : btopThermalColor10(segPct10))
                                                          : track;
                                    fb_.fillRect({sx, barY, segW, barH}, col);
                                }
                                break;
                            }
                        }
                    }
                }
                break;
            }

            case Kind::NetActivity: {
                if (r.w < 40 || r.h < 22) break;
                const auto &c = static_cast<const ActivityCard &>(st);
                const BitmapFont *rf = c.rateFont;
                const BitmapFont *lf = c.labelFont;
                const int fontSize = c.fontSize;
                const int headerH = c.headerH;
                const int bodyY = c.bodyY;
                const int graphH = c.graphH;
                const bool graphStyle = c.graphStyle;
                const std::string_view rxTxt = c.rxText.view();
                const std::string_view txTxt = c.txText.view();
                // Short wide graphs put rates in the header; narrow cards keep the header for the label/usage
                // and place rates in opposite graph corners so nothing clips.
                const bool ratesInHeader = graphStyle && graphH < 2 * c.textH + 10 && c.extraText.empty() &&
                                           (!rf || c.headerRatesFit);

                const double linkBps = c.scaleMaxBps;
                const double logMin = c.logMinBps;
                const double logMax = std::max(logMin * 10.0, linkBps);
                const double lMin = std::log10(logMin), lSpan = std::log10(logMax) - lMin;

                const int colW = 2, colStep = 3;
                const int maxCols = std::max(1, r.w / colStep);
                const int n = static_cast<int>(std::min(c.rxHist.size(), c.txHist.size()));
                const int start = std::max(0, n - maxCols);
                auto rxAt = [&](int i) { return c.rxHist[static_cast<size_t>(i)]; };
                auto txAt = [&](int i) { return c.txHist[static_cast<size_t>(i)]; };

                // "window": per-direction max over what is on screen, so a burst stops
                // dominating as soon as it scrolls off. Floor keeps idle noise from filling it.
                double winRx = 1024.0, winTx = 1024.0;
                if (c.scale == ActivityCard::Scale::Window) {
                    for (int i = start; i < n; ++i) {
                        winRx = std::max(winRx, static_cast<double>(rxAt(i)));
                        winTx = std::max(winTx, static_cast<double>(txAt(i)));
                    }
                }
                auto frac = [&](double v, double winMax) -> double {
                    if (v <= 0.0) return 0.0;
                    if (c.scale == ActivityCard::Scale::Window) return std::clamp(v / winMax, 0.0, 1.0);
                    if (c.scale == ActivityCard::Scale::Linear) return std::clamp(v / linkBps, 0.0, 1.0);
                    return std::clamp((std::log10(v) - lMin) / lSpan, 0.0, 1.0);  // log
                };
                // Colour by intensity on the same scale the graph uses (bars style: linear to max).
                auto pmOf = [&](double v, double winMax) {
                    const double f = c.barsStyle ? (v / std::max(1.0, c.barsScaleMaxBps)) : frac(v, winMax);
                    return std::clamp(static_cast<int>(f * 1000.0 + 0.5), 0, 1000);
                };
                const double curRx = c.rxHist.empty() ? 0.0 : c.rxHist.back();
                const double curTx = c.txHist.empty() ? 0.0 : c.txHist.back();
                const Color rxNowCol = activityRxColor10(pmOf(curRx, winRx));
                const Color txNowCol = activityTxColor10(pmOf(curTx, winTx));

                if (stripY1 > r.y && stripY0 < r.y + headerH) {
                    int x = r.x;
                    if (c.icon) {
                        fb_.drawIcon(x, r.y + (headerH - c.icon->size) / 2, *c.icon, theme.accent);
                        x += c.icon->size + 4;
                    }
                    int labelRight = c.diskMode ? r.right() : r.right() - 11;  // leave room for the state dot
                    if (ratesInHeader && rf) {
                        const int txW = fb_.measureText(*rf, txTxt);
                        const int rxW = fb_.measureText(*rf, rxTxt);
                        const int txX = labelRight - txW + 1;
                        const int rxX = txX - 4 - rxW;
                        fb_.drawText({txX, r.y, txW, headerH}, *rf, txTxt, txNowCol, AlignLeft | AlignVCenter);
                        fb_.drawText({rxX, r.y, rxW, headerH}, *rf, rxTxt, rxNowCol, AlignLeft | AlignVCenter);
                        labelRight = rxX - 4;
                    } else if (!c.extraText.empty() && rf) {
                        const int exW = fb_.measureText(*rf, c.extraText.view());
                        fb_.drawText({labelRight - exW, r.y, exW + 1, headerH},
                                     *rf, c.extraText.view(), btopThermalColor10(c.pct10), AlignRight | AlignVCenter);
                        labelRight -= exW + 4;
                    }
                    if (lf) {
                        const Rect lr{x, r.y, std::max(0, labelRight - x + 1), headerH};
                        fb_.setClip(lr);
                        fb_.drawText(lr, *lf, c.label, theme.foreground, AlignLeft | AlignVCenter);
                        fb_.setClip(r);
                    }

                    const Color stateColor = c.up ? Color::rgba(0x34, 0xc7, 0x59) : Color::rgba(0xff, 0x3b, 0x30);
                    if (!c.diskMode) fb_.fillCircle(static_cast<float>(r.right() - 4),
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
                    auto hline = [&](int yy) {
                        if (yy >= stripY0 && yy < stripY1) fb_.fillRect({g.x, yy, g.w, 1}, gridCol);
                    };
                    const int halfMin = std::min(halfUp, halfDown);
                    auto mark = [&](double f) {
                        const int k = static_cast<int>(f * halfMin + 0.5);
                        if (k < 3 || k >= halfMin) return;
                        hline(midY - k);
                        hline(midY + k);
                    };
                    if (c.scale == ActivityCard::Scale::Log) {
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
                        const double fRx = frac(rxAt(i), winRx);
                        const double fTx = frac(txAt(i), winTx);
                        int hu = static_cast<int>(fRx * halfUp + 0.5);
                        int hd = static_cast<int>(fTx * halfDown + 0.5);
                        if (rxAt(i) > 0.0f && hu == 0 && fRx > 0.0) hu = 1;
                        if (txAt(i) > 0.0f && hd == 0 && fTx > 0.0) hd = 1;
                        if (hu > 0) fb_.fillRect({gx, midY - hu + 1, colW, hu}, activityRxColor10(static_cast<int>(fRx * 1000.0 + 0.5)));
                        if (hd > 0) fb_.fillRect({gx, midY + 1, colW, hd}, activityTxColor10(static_cast<int>(fTx * 1000.0 + 0.5)));
                    }

                    // Current rates in the corners, on a dark backing so they read over the graph.
                    if (rf && !ratesInHeader) {
                        const int th = rf->lineHeight > 0 ? rf->lineHeight : fontSize;
                        auto labelAt = [&](std::string_view txt, int xPos, int yPos, uint8_t hAlign, Color col) {
                            const int tw = std::min(g.w, fb_.measureText(*rf, txt) + 2);
                            const Rect box{xPos, yPos, tw, std::min(th, g.h)};
                            if (box.y + box.h <= stripY0 || box.y >= stripY1) return;
                            fb_.fillRect(box, Color::rgba(10, 15, 22, 200));
                            fb_.drawText(box, *rf, txt, col, hAlign | AlignVCenter);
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

                auto drawSegRow = [&](const Rect &rowRect, std::string_view glyph, std::string_view rateText, int ratioPermille, Color (*ramp)(int)) {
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

                drawSegRow({r.x, bodyY, r.w, rowH}, c.diskMode ? "R" : "↓", c.rxRate.view(), c.rxPermille, activityRxColor10);
                drawSegRow({r.x, bodyY + rowH, r.w, r.bottom() - (bodyY + rowH) + 1}, c.diskMode ? "W" : "↑", c.txRate.view(), c.txPermille, activityTxColor10);
                break;
            }

            case Kind::SensorDot: {
                if (r.w < 10 || r.h < 8) break;
                const auto &c = static_cast<const SensorDotCard &>(st);
                const int dotSize = c.dotSize;
                const Color ledColor = c.tint.valid ? c.tint : Color::rgba(0xff, 0x9f, 0x0a);

                const float cy = static_cast<float>(r.y) + r.h / 2.0f;
                const float cx = static_cast<float>(r.x) + dotSize / 2.0f;
                Color halo = ledColor;
                halo.a = 70;
                fb_.fillCircle(cx, cy, dotSize / 2.0f + 1.5f, halo);
                fb_.fillCircle(cx, cy, dotSize / 2.0f, ledColor);

                if (!c.hasText) break;
                const Rect textRect{r.x + dotSize + 2, r.y, c.textW, r.h};
                fb_.setClip(textRect);
                const int xOff = (c.overflow == SensorDotCard::Overflow::Scroll) ? -c.scrollOffset : 0;
                fb_.drawText(textRect, *c.font, c.text(), theme.foreground, AlignLeft | AlignVCenter, xOff);
                break;
            }

            case Kind::HaSensor: {
                const auto &c = static_cast<const HaSensorCard &>(st);
                drawIconTextRow(fb_, r, c.icon, theme.accent, c.font, c.text.empty() ? "--" : c.text.view(), theme.foreground, c.spacing);
                break;
            }

            case Kind::Placeholder: {
                const auto &c = static_cast<const IconTextCard &>(st);
                drawIconTextRow(fb_, r, c.icon, theme.accent, c.font, c.label, theme.foreground, c.spacing);
                break;
            }

            case Kind::Button: {
                const auto &c = static_cast<const IconTextCard &>(st);
                if (c.label.empty()) {
                    if (c.icon) fb_.drawIcon(r.x + (r.w - c.icon->size) / 2, r.y + (r.h - c.icon->size) / 2, *c.icon, theme.accent);
                } else {
                    drawIconTextRow(fb_, r, c.icon, theme.accent, c.font, c.label, theme.foreground, c.spacing);
                }
                break;
            }

            case Kind::PageSwitcher: {
                const int n = static_cast<int>(cfg.pages.size());
                if (n <= 0) break;
                const auto &c = static_cast<const PageSwitcherCard &>(st);
                for (size_t i = 0; i < c.tabCount; ++i) {
                    const bool isPage = i < static_cast<size_t>(n);
                    const bool active = isPage && static_cast<int>(i) == currentPage_;
                    const Rect &tr = c.tabs[i];
                    if (tr.empty()) continue;

                    fb_.setClip(tr);
                    if (fb_.clip().empty()) continue;
                    // "links" tabs are drawn like inactive pages.
                    const NinePatchAsset *np = active ? c.activeNp : c.inactiveNp;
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
                    if (const BitmapFont *fnt = active ? c.activeFont : c.inactiveFont) {
                        const Rect textBox{tr.x + 3, tr.y, std::max(0, tr.w - 6), tr.h};
                        fb_.drawText(textBox, *fnt, c.titles[i], active ? c.activeColor : c.inactiveColor, AlignCenter);
                    }
                }
                fb_.setClip(r);
                break;
            }

            case Kind::PipeWireErrors: {
                if (r.w < 24 || r.h < 18) break;
                const auto &c = static_cast<const PipeWireCard &>(st);
                const BitmapFont *valFont = c.valFont;
                const BitmapFont *boldFont = c.boldFont;
                const IconAsset *ic = c.icon;

                const int row1H = r.h / 2;
                const int row2H = r.h - row1H;
                const int row1Y = r.y;
                const int row2Y = r.y + row1H;

                const int iconW = ic ? ic->size : 0;
                const int errW = boldFont ? fb_.measureText(*boldFont, c.label)
                                          : (valFont ? fb_.measureText(*valFont, c.label) : 0);
                const int leftColW = std::max(iconW, errW) + 2;
                const int leftX = r.x + ((r.w >= leftColW + 92) ? 2 : 0);
                const int colGap = (r.w >= leftColW + 84) ? 6 : 3;

                if (ic && stripY1 > row1Y && stripY0 < row1Y + row1H) {
                    const int ix = leftX + (leftColW - ic->size) / 2;
                    const int iy = row1Y + (row1H - ic->size) / 2;
                    fb_.drawIcon(ix, iy, *ic, c.iconColor);
                }
                if (const BitmapFont *lf = boldFont ? boldFont : valFont) {
                    if (stripY1 > row2Y && stripY0 < row2Y + row2H) {
                        fb_.drawText({leftX, row2Y, leftColW, row2H}, *lf, c.label, c.labelColor, AlignCenter);
                    }
                }

                const int rightX = leftX + leftColW + colGap;
                const int rightPad = (r.w >= leftColW + 92) ? 2 : 0;
                const int rightEdge = r.right() + 1 - rightPad;
                const int rightW = std::max(0, rightEdge - rightX);
                if (valFont && rightW > 0) {
                    const int spaceW = (rightW >= fb_.measureText(*valFont, c.outLabel) + 4 + fb_.measureText(*valFont, "0/0/0")) ? 4 : 1;

                    auto drawCounterRow = [&](int ry, int rh, std::string_view prefix,
                                              uint32_t c1m, uint32_t c10m, uint32_t cTot) {
                        if (stripY1 <= ry || stripY0 >= ry + rh) return;
                        const int prefixW = fb_.measureText(*valFont, prefix);
                        fb_.setClip({rightX, ry, rightW, rh});
                        if (!c.counts.connected) {
                            const std::string_view disc = "-/-/-";
                            const int valW = fb_.measureText(*valFont, disc);
                            const int startX = std::max(rightX, rightEdge - (prefixW + spaceW + valW));
                            fb_.drawText({startX, ry, prefixW, rh}, *valFont, prefix, theme.muted,
                                         AlignLeft | AlignVCenter);
                            fb_.drawText({startX + prefixW + spaceW, ry, valW, rh}, *valFont, disc, theme.muted,
                                         AlignLeft | AlignVCenter);
                        } else {
                            TextBuf<16> s1;
                            TextBuf<32> sRest;
                            s1.format("%u", static_cast<unsigned>(c1m));
                            sRest.format("/%u/%u", static_cast<unsigned>(c10m), static_cast<unsigned>(cTot));
                            const BitmapFont *f1 = (c1m > 0 && boldFont) ? boldFont : valFont;
                            const Color col1 = (c1m > 0) ? c.alertColor : theme.foreground;
                            const int w1 = fb_.measureText(*f1, s1.view());
                            const int wRest = fb_.measureText(*valFont, sRest.view());
                            const int totalW = prefixW + spaceW + w1 + wRest;
                            const int startX = std::max(rightX, rightEdge - totalW);
                            fb_.drawText({startX, ry, prefixW, rh}, *valFont, prefix, theme.muted,
                                         AlignLeft | AlignVCenter);
                            const int numX = startX + prefixW + spaceW;
                            fb_.drawText({numX, ry, w1, rh}, *f1, s1.view(), col1, AlignLeft | AlignVCenter);
                            fb_.drawText({numX + w1, ry, wRest, rh}, *valFont, sRest.view(), theme.foreground,
                                         AlignLeft | AlignVCenter);
                        }
                        fb_.setClip(r);
                    };

                    drawCounterRow(row1Y, row1H, c.outLabel, c.counts.out1m, c.counts.out10m, c.counts.outTotal);
                    drawCounterRow(row2Y, row2H, c.inLabel, c.counts.in1m, c.counts.in10m, c.counts.inTotal);
                }
                break;
            }

            case Kind::Spacer:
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
