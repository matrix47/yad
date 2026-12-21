#pragma once

#include "yad/types.hpp"
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace yad {

// Read-only view of a contiguous array. The page tree below is made of these, so it can sit in
// flash (a config generated at build time by tools/cfggen) or in an arena owned by the
// DashboardConfig (a config parsed at run time).
template <typename T>
class Span {
public:
    constexpr Span() = default;
    constexpr Span(const T *data, size_t size) : data_(data), size_(size) {}
    template <size_t N>
    constexpr Span(const T (&arr)[N]) : data_(arr), size_(N) {}

    constexpr const T *begin() const { return data_; }
    constexpr const T *end() const { return data_ + size_; }
    constexpr const T *data() const { return data_; }
    constexpr size_t size() const { return size_; }
    constexpr bool empty() const { return size_ == 0; }
    constexpr const T &operator[](size_t i) const { return data_[i]; }

private:
    const T *data_ = nullptr;
    size_t size_ = 0;
};

struct ParamValue {
    enum class Type { Null, Bool, Double, String };
    Type type = Type::Null;
    bool bVal = false;
    double dVal = 0.0;
    // The value as text, for every type but Null: a number or bool keeps its text too (written
    // when the config is loaded), so a card can hold any text param as a view.
    std::string_view sVal;

    // The text NUL-terminated in buf, to parse a quoted number ("60") from; false when it is empty
    // or too long to be one.
    template <size_t N>
    bool quotedNumber(char (&buf)[N]) const {
        if (sVal.empty() || sVal.size() >= N) return false;
        std::memcpy(buf, sVal.data(), sVal.size());
        buf[sVal.size()] = '\0';
        return true;
    }

    static std::string numberText(double v) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%.6g", v);
        return std::string(buf);
    }

    std::string asString(const std::string &fallback = {}) const {
        if (type == Type::Null) return fallback;
        if (type == Type::String || !sVal.empty()) return std::string(sVal);
        if (type == Type::Bool) return bVal ? "true" : "false";
        return numberText(dVal);
    }

    // As asString, without a copy: views into the config (or into `fallback`).
    std::string_view text(std::string_view fallback = {}) const {
        if (type == Type::Null) return fallback;
        if (type == Type::String || !sVal.empty()) return sVal;
        if (type == Type::Bool) return bVal ? "true" : "false";
        return fallback;  // a number without its text (a ParamValue built by hand)
    }

    double asDouble(double fallback = 0.0) const {
        if (type == Type::Double) return dVal;
        if (type == Type::Bool) return bVal ? 1.0 : 0.0;
        if (char buf[64]; type == Type::String && quotedNumber(buf)) {
            char *end = nullptr;
            const double v = std::strtod(buf, &end);
            if (end != buf) return v;
        }
        return fallback;
    }

    int asInt(int fallback = 0) const {
        if (type == Type::Double) return static_cast<int>(dVal >= 0 ? dVal + 0.5 : dVal - 0.5);
        if (type == Type::Bool) return bVal ? 1 : 0;
        if (char buf[64]; type == Type::String && quotedNumber(buf)) return std::atoi(buf);
        return fallback;
    }

    bool asBool(bool fallback = false) const {
        if (type == Type::Bool) return bVal;
        if (type == Type::Double) return dVal != 0.0;
        if (type == Type::String) {
            if (sVal == "true" || sVal == "1" || sVal == "on") return true;
            if (sVal == "false" || sVal == "0" || sVal == "off") return false;
        }
        return fallback;
    }
};

struct ParamEntry {
    std::string_view key;
    ParamValue value;
};

// Card parameters: a read-only view of key/value entries. Identical card_params repeated
// across pages (a header/footer row on every page) share one entry array.
class ParamMap {
public:
    constexpr ParamMap() = default;
    constexpr explicit ParamMap(Span<ParamEntry> entries) : entries_(entries) {}

    bool contains(std::string_view key) const { return find(key) != nullptr; }
    size_t size() const { return entries_.size(); }
    Span<ParamEntry> entries() const { return entries_; }

    std::string getString(std::string_view key, const std::string &fallback = {}) const {
        const ParamValue *v = find(key);
        return v ? v->asString(fallback) : fallback;
    }
    // A text param as a view into the config, which outlives the cards built from it.
    std::string_view getText(std::string_view key, std::string_view fallback = {}) const {
        const ParamValue *v = find(key);
        return v ? v->text(fallback) : fallback;
    }
    double getDouble(std::string_view key, double fallback = 0.0) const {
        const ParamValue *v = find(key);
        return v ? v->asDouble(fallback) : fallback;
    }
    int getInt(std::string_view key, int fallback = 0) const {
        const ParamValue *v = find(key);
        return v ? v->asInt(fallback) : fallback;
    }
    bool getBool(std::string_view key, bool fallback = false) const {
        const ParamValue *v = find(key);
        return v ? v->asBool(fallback) : fallback;
    }

    const ParamValue *find(std::string_view key) const {
        for (const auto &e : entries_) {
            if (e.key == key) return &e.value;
        }
        return nullptr;
    }

private:
    Span<ParamEntry> entries_;
};

struct ThemeConfig {
    Color background = Color::rgba(0x0a, 0x0f, 0x16);
    Color foreground = Color::rgba(0xe6, 0xed, 0xf3);
    Color muted = Color::rgba(0x7d, 0x8f, 0xa3);
    Color accent = Color::rgba(0x00, 0xa5, 0xdb);
    std::string fontFamily = "Terminus";
    int fontSize = 12;
    int outerMargin = 4;
    int rowGap = 4;
    std::string defaultNinePatch = "card.9.png";
    // btop_bar usage-bar defaults; a card's own "bar_style" / "bar_height" win.
    std::string barStyle = "segments";  // segments | solid | gradient | rail
    int barHeight = 0;                  // 0 = automatic (7 px, less on short cards)
};

struct HomeAssistantConfig {
    std::string url;
    bool tlsVerify = true;
    std::string token;
    std::string tokenEnv = "HA_TOKEN";
    std::string tokenFile = "~/.config/G19Daemon/ha_token";
};

struct NodeExporterTarget {
    std::string name;  // e.g. "pc", "nas", or "default"
    std::vector<std::string> urls;
    int pollMs = 2000;
    int inactivePollMs = 0;  // 0 = pause polling when exporter isn't used on current page
    bool collectFilter = true;  // append ?collect[]=... when querying /metrics
    bool tlsVerify = true;
    double cpuFreqGhz = 0.0;    // shown with load when the host reports no CPU frequency (fixed-clock CPUs)
    double loadBaseline = 0.0;  // subtracted from load: idle hosts whose kernel threads always count as load
    std::vector<std::string> systemdIgnore;  // failed systemd unit names treated as expected
};

// ColumnConfig, RowConfig and PageConfig are emitted field by field (in declaration order)
// by tools/cfggen: a new field must be added there too, or generated configs leave it at its
// default. The cfggen_* ctests compare generated against parsed configs.
struct ColumnConfig {
    SizeSpec width{SizeSpec::Mode::Stretch, 1.0};
    SizeSpec cardWidth{SizeSpec::Mode::Stretch, 0.0};
    SizeSpec cardHeight{SizeSpec::Mode::Stretch, 0.0};
    uint8_t alignment = AlignCenter;
    bool hasAlignment = false;
    std::string_view ninePatch;
    Margins padding;
    Color background = Color{0, 0, 0, 255, false};  // invalid = none
    std::string_view cardType;
    ParamMap cardParams;
};

struct RowConfig {
    SizeSpec height{SizeSpec::Mode::Stretch, 1.0};
    int gap = 4;
    Span<ColumnConfig> columns;
};

struct PageConfig {
    std::string_view name = "Main";
    int refreshMs = 0;  // 0 = inherit DashboardConfig::refreshMs
    std::string_view tapAction;    // "", "home", "next" or "prev": what a tap outside a page switcher does
    bool fullscreen = false;  // ignore theme outer_margin / row_gap on this page
    Span<RowConfig> rows;
};

struct GeneratedDashboard;

struct DashboardConfig {
    std::string pluginId = "yad";
    std::string pluginName = "YAD";
    std::string hostname;
    int refreshMs = 1000;
    ThemeConfig theme;
    HomeAssistantConfig homeAssistant;
    std::vector<NodeExporterTarget> nodeExporters;
    // The page tree: read-only, in flash for a generated config, else in `storage`.
    Span<PageConfig> pages;
    // Owns the page tree of a config parsed at run time; copies share it. Empty for a
    // generated config.
    std::shared_ptr<const void> storage;

    static bool loadFromJson(const char *jsonData, size_t jsonLen, DashboardConfig &out, std::string *error = nullptr);
    static bool loadFromJson(const std::string &jsonText, DashboardConfig &out, std::string *error = nullptr);
    static bool loadFromFile(const std::string &path, DashboardConfig &out, std::string *error = nullptr);
    // A config generated at build time (tools/cfggen): the page tree stays in flash.
    static bool loadGenerated(const GeneratedDashboard &gen, DashboardConfig &out,
                              std::string *error = nullptr);
};

// What tools/cfggen emits: the top-level settings as JSON (parsed at boot; small), and the
// page tree as constant data.
struct GeneratedDashboard {
    const char *settingsJson;
    size_t settingsLen;
    Span<PageConfig> pages;
};


SizeSpec parseSizeSpecString(const std::string &s, const SizeSpec &fallback = {});
uint8_t parseAlignment(std::string_view text);
std::vector<std::string> extractWatchedEntities(const DashboardConfig &config);

}  // namespace yad
