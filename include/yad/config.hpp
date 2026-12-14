#pragma once

#include "yad/types.hpp"
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace yad {

struct ParamValue {
    enum class Type { Null, Bool, Double, String };
    Type type = Type::Null;
    bool bVal = false;
    double dVal = 0.0;
    std::string sVal;

    std::string asString(const std::string &fallback = {}) const {
        if (type == Type::String) return sVal;
        if (type == Type::Bool) return bVal ? "true" : "false";
        if (type == Type::Double) {
            char buf[48];
            std::snprintf(buf, sizeof(buf), "%.6g", dVal);
            return std::string(buf);
        }
        return fallback;
    }

    double asDouble(double fallback = 0.0) const {
        if (type == Type::Double) return dVal;
        if (type == Type::Bool) return bVal ? 1.0 : 0.0;
        if (type == Type::String && !sVal.empty()) {
            char *end = nullptr;
            double v = std::strtod(sVal.c_str(), &end);
            if (end && end != sVal.c_str()) return v;
        }
        return fallback;
    }

    int asInt(int fallback = 0) const {
        if (type == Type::Double) return static_cast<int>(dVal >= 0 ? dVal + 0.5 : dVal - 0.5);
        if (type == Type::Bool) return bVal ? 1 : 0;
        if (type == Type::String && !sVal.empty()) return std::atoi(sVal.c_str());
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

// Card parameters. Copies share one immutable entry list (copy-on-write), so identical
// card_params repeated across pages (a header/footer row on every page) cost memory once;
// that matters on boards without PSRAM.
class ParamMap {
public:
    using Entries = std::vector<std::pair<std::string, ParamValue>>;

    void reserve(size_t n) { mut().reserve(n); }
    void shrinkToFit() { if (entries_ && entries_.use_count() == 1) entries_->shrink_to_fit(); }

    bool contains(std::string_view key) const { return find(key) != nullptr; }
    size_t size() const { return entries_ ? entries_->size() : 0; }
    const Entries *entries() const { return entries_.get(); }

    void set(const std::string &key, ParamValue v) {
        Entries &e = mut();
        for (auto &kv : e) {
            if (kv.first == key) {
                kv.second = std::move(v);
                return;
            }
        }
        e.emplace_back(key, std::move(v));
    }

    std::string getString(std::string_view key, const std::string &fallback = {}) const {
        const ParamValue *v = find(key);
        return v ? v->asString(fallback) : fallback;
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

private:
    Entries &mut() {
        if (!entries_) entries_ = std::make_shared<Entries>();
        else if (entries_.use_count() > 1) entries_ = std::make_shared<Entries>(*entries_);
        return *entries_;
    }
    const ParamValue *find(std::string_view key) const {
        if (!entries_) return nullptr;
        for (const auto &kv : *entries_) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }

    std::shared_ptr<Entries> entries_;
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
};

struct ColumnConfig {
    SizeSpec width{SizeSpec::Mode::Stretch, 1.0};
    SizeSpec cardWidth{SizeSpec::Mode::Stretch, 0.0};
    SizeSpec cardHeight{SizeSpec::Mode::Stretch, 0.0};
    uint8_t alignment = AlignCenter;
    bool hasAlignment = false;
    std::string ninePatch;
    Margins padding;
    Color background = Color::invalid();
    std::string cardType;
    ParamMap cardParams;
};

struct RowConfig {
    SizeSpec height{SizeSpec::Mode::Stretch, 1.0};
    int gap = 4;
    std::vector<ColumnConfig> columns;
};

struct PageConfig {
    std::string name = "Main";
    int refreshMs = 0;  // 0 = inherit DashboardConfig::refreshMs
    std::string tapAction;    // "", "home", "next" or "prev": what a tap outside a page switcher does
    bool fullscreen = false;  // ignore theme outer_margin / row_gap on this page
    std::vector<RowConfig> rows;
};

// Immich photo source for "photo" cards: a random asset every intervalMs, shown fitted with bars.
struct ImmichConfig {
    std::string url;                       // e.g. "http://192.168.1.10:2283"
    std::string apiKey;                    // needs asset.read + asset.view
    std::string apiKeyEnv = "IMMICH_API_KEY";
    std::string apiKeyFile;
    int intervalMs = 10000;
    std::vector<std::string> albumIds;     // optional: pick only from these albums
    bool favoritesOnly = false;
    std::string orientation;               // "" (any), "landscape" or "portrait"
    std::string size = "preview";          // thumbnail size requested from Immich
    bool tlsVerify = true;
};

struct DashboardConfig {
    std::string pluginId = "yad";
    std::string pluginName = "YAD";
    std::string hostname;
    int refreshMs = 1000;
    ThemeConfig theme;
    HomeAssistantConfig homeAssistant;
    ImmichConfig immich;
    std::vector<NodeExporterTarget> nodeExporters;
    std::vector<PageConfig> pages;

    static bool loadFromJson(const char *jsonData, size_t jsonLen, DashboardConfig &out, std::string *error = nullptr);
    static bool loadFromJson(const std::string &jsonText, DashboardConfig &out, std::string *error = nullptr);
    static bool loadFromFile(const std::string &path, DashboardConfig &out, std::string *error = nullptr);
};

SizeSpec parseSizeSpecString(const std::string &s, const SizeSpec &fallback = {});
uint8_t parseAlignment(const std::string &text);
std::vector<std::string> extractWatchedEntities(const DashboardConfig &config);

}  // namespace yad
