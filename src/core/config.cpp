#include "yad/config.hpp"
#include "yad/json_view.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <sstream>
#include <unordered_set>
#include <vector>

namespace yad {

static std::string toLowerTrim(const std::string &in) {
    size_t a = 0;
    while (a < in.size() && std::isspace(static_cast<unsigned char>(in[a]))) ++a;
    size_t b = in.size();
    while (b > a && std::isspace(static_cast<unsigned char>(in[b - 1]))) --b;
    std::string out = in.substr(a, b - a);
    for (char &ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

SizeSpec parseSizeSpecString(const std::string &raw, const SizeSpec &fallback) {
    const std::string s = toLowerTrim(raw);
    if (s.empty() || s == "auto") return {SizeSpec::Mode::Stretch, 1.0};
    if (s.back() == '%') {
        const std::string num = s.substr(0, s.size() - 1);  // named: end points into it
        char *end = nullptr;
        double v = std::strtod(num.c_str(), &end);
        if (end && *end == '\0' && v > 0) return {SizeSpec::Mode::Percent, v};
    }
    if (s.back() == '*') {
        std::string num = toLowerTrim(s.substr(0, s.size() - 1));
        if (num.empty()) return {SizeSpec::Mode::Stretch, 1.0};
        char *end = nullptr;
        double v = std::strtod(num.c_str(), &end);
        if (end && *end == '\0' && v > 0) return {SizeSpec::Mode::Stretch, v};
    }
    std::string px = s;
    if (px.size() > 2 && px.substr(px.size() - 2) == "px") px.resize(px.size() - 2);
    char *end = nullptr;
    double v = std::strtod(px.c_str(), &end);
    if (end && *end == '\0' && v > 0) return {SizeSpec::Mode::FixedPx, v};
    return fallback;
}

static std::string jsonUnescape(const json::Value &v) {
    if (!v.isString()) return {};
    const std::string_view raw = v.raw();
    if (raw.size() < 2) return {};
    const std::string_view inner = raw.substr(1, raw.size() - 2);
    if (inner.find('\\') == std::string_view::npos) return std::string(inner);
    // Unescaped UTF-8 is always <= raw.size() - 2 bytes, so raw.size() always fits + NUL.
    std::string buf(raw.size(), '\0');
    const std::string_view decoded = v.text(buf.data(), buf.size());
    buf.resize(decoded.size());
    return buf;
}

static SizeSpec parseSizeSpecJson(const json::Value &item, const SizeSpec &fallback) {
    if (!item.valid() || item.type() == json::Type::Null) return fallback;
    if (item.isNumber()) {
        const double v = item.number();
        return (v > 0) ? SizeSpec{SizeSpec::Mode::FixedPx, v} : fallback;
    }
    if (item.isString()) return parseSizeSpecString(jsonUnescape(item), fallback);
    return fallback;
}

uint8_t parseAlignment(std::string_view text) {
    uint8_t align = 0;
    auto is = [](std::string_view tok, std::string_view word) {
        if (tok.size() != word.size()) return false;
        for (size_t i = 0; i < tok.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(tok[i])) != word[i]) return false;
        }
        return true;
    };
    size_t start = 0;
    auto flush = [&](size_t end) {
        const std::string_view tok = text.substr(start, end - start);
        if (is(tok, "left")) align |= AlignLeft;
        else if (is(tok, "right")) align |= AlignRight;
        else if (is(tok, "hcenter")) align |= AlignHCenter;
        else if (is(tok, "top")) align |= AlignTop;
        else if (is(tok, "bottom")) align |= AlignBottom;
        else if (is(tok, "vcenter")) align |= AlignVCenter;
        else if (is(tok, "center")) align |= AlignCenter;
    };
    for (size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch == '|' || ch == ',' || std::isspace(static_cast<unsigned char>(ch))) {
            flush(i);
            start = i + 1;
        }
    }
    flush(text.size());
    if (align == 0) return AlignCenter;
    if ((align & AlignHMask) == 0) align |= AlignHCenter;
    if ((align & AlignVMask) == 0) align |= AlignVCenter;
    return align;
}

static Margins parseMarginsJson(const json::Value &val) {
    if (!val.valid()) return {};
    if (val.isNumber()) {
        const int m = static_cast<int>(val.number());
        return {m, m, m, m};
    }
    if (val.isArray()) {
        double items[4] = {};
        int n = 0;
        val.forEachItem([&](const json::Value &it) {
            if (n < 4) items[n] = it.number();
            ++n;
        });
        if (n == 4) {
            return {
                static_cast<int>(items[3]),
                static_cast<int>(items[0]),
                static_cast<int>(items[1]),
                static_cast<int>(items[2])
            };
        }
        if (n == 2) {
            const int v = static_cast<int>(items[0]);
            const int h = static_cast<int>(items[1]);
            return {h, v, h, v};
        }
    }
    return {};
}

static std::string jsonStr(const json::Value &obj, std::string_view key, const std::string &fallback = {}) {
    const json::Value v = obj.get(key);
    return v.isString() ? jsonUnescape(v) : fallback;
}

static int jsonInt(const json::Value &obj, std::string_view key, int fallback = 0) {
    const json::Value v = obj.get(key);
    return v.isNumber() ? static_cast<int>(v.number()) : fallback;
}

static bool jsonBool(const json::Value &obj, std::string_view key, bool fallback = false) {
    const json::Value v = obj.get(key);
    return v.isBool() ? v.isTrue() : fallback;
}

namespace {

// Owns the page tree of a config parsed at run time. Deques keep element addresses stable,
// so the views handed out stay valid while more is added.
struct ConfigStorage {
    std::deque<std::string> strings;
    std::deque<std::vector<ParamEntry>> params;
    std::deque<std::vector<ColumnConfig>> columns;
    std::deque<std::vector<RowConfig>> rows;
    std::vector<PageConfig> pages;

    template <typename T>
    static Span<T> keep(std::deque<std::vector<T>> &pool, std::vector<T> v) {
        if (v.empty()) return {};
        v.shrink_to_fit();
        pool.push_back(std::move(v));
        return Span<T>(pool.back().data(), pool.back().size());
    }
};

// Parse-time state: the storage being filled plus lookup tables that are only needed while
// parsing, so they live on the stack and not in the config.
struct PageParser {
    ConfigStorage &store;
    std::unordered_set<std::string_view> stringIndex;
    // Identical card_params objects (same keys and values in the same order) share one array.
    std::vector<ParamMap> paramCache;

    std::string_view str(std::string_view v) {
        if (auto it = stringIndex.find(v); it != stringIndex.end()) return *it;
        store.strings.emplace_back(v);
        const std::string_view stored(store.strings.back());
        stringIndex.insert(stored);
        return stored;
    }

    std::string_view jsonString(const json::Value &v) {
        const std::string_view raw = v.raw();
        if (raw.size() < 2) return str({});
        const std::string_view inner = raw.substr(1, raw.size() - 2);
        if (inner.find('\\') == std::string_view::npos) return str(inner);
        const std::string decoded = jsonUnescape(v);
        return str(decoded);
    }
};

}  // namespace

static std::string_view jsonSv(PageParser &st, const json::Value &obj, std::string_view key,
                               std::string_view fallback = {}) {
    const json::Value v = obj.get(key);
    return v.isString() ? st.jsonString(v) : st.str(fallback);
}

static bool sameParamEntries(const std::vector<ParamEntry> &a, Span<ParamEntry> b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].key != b[i].key) return false;
        const ParamValue &va = a[i].value;
        const ParamValue &vb = b[i].value;
        if (va.type != vb.type || va.bVal != vb.bVal || va.dVal != vb.dVal || va.sVal != vb.sVal) return false;
    }
    return true;
}

static ParamMap internParams(PageParser &st, const json::Value &obj) {
    if (!obj.isObject()) return {};
    std::vector<ParamEntry> entries;
    obj.forEachMember([&](const json::Value &k, const json::Value &child) {
        ParamValue pv;
        if (child.isBool()) {
            pv.type = ParamValue::Type::Bool;
            pv.bVal = child.isTrue();
            pv.sVal = pv.bVal ? "true" : "false";
        } else if (child.isNumber()) {
            pv.type = ParamValue::Type::Double;
            pv.dVal = child.number();
            pv.sVal = st.str(ParamValue::numberText(pv.dVal));
        } else if (child.isString()) {
            pv.type = ParamValue::Type::String;
            pv.sVal = st.jsonString(child);
        }
        const std::string_view key = st.jsonString(k);
        // A repeated key keeps its first position and its last value, as JSON objects do.
        auto it = std::find_if(entries.begin(), entries.end(), [&](const ParamEntry &e) { return e.key == key; });
        if (it != entries.end()) it->value = pv;
        else entries.push_back({key, pv});
    });
    if (entries.empty()) return {};
    for (const ParamMap &existing : st.paramCache) {
        if (sameParamEntries(entries, existing.entries())) return existing;
    }
    ParamMap pm(ConfigStorage::keep(st.store.params, std::move(entries)));
    st.paramCache.push_back(pm);
    return pm;
}

static Span<RowConfig> parseRows(PageParser &st, const json::Value &rowsArr) {
    if (!rowsArr.isArray()) return {};
    std::vector<RowConfig> rows;
    rowsArr.forEachItem([&](const json::Value &ro) {
        if (!ro.isObject()) return;
        RowConfig row;
        row.height = parseSizeSpecJson(ro.get("height"), {SizeSpec::Mode::Stretch, 1.0});
        row.gap = jsonInt(ro, "gap", 4);

        const json::Value colsArr = ro.get("columns");
        if (colsArr.isArray()) {
            std::vector<ColumnConfig> columns;
            colsArr.forEachItem([&](const json::Value &co) {
                if (!co.isObject()) return;
                ColumnConfig col;
                col.width = parseSizeSpecJson(co.get("width"), {SizeSpec::Mode::Stretch, 1.0});
                col.cardWidth = parseSizeSpecJson(co.get("card_width"), {SizeSpec::Mode::Stretch, 0.0});
                col.cardHeight = parseSizeSpecJson(co.get("card_height"), {SizeSpec::Mode::Stretch, 0.0});
                const json::Value al = co.get("alignment");
                if (al.isString()) {
                    col.hasAlignment = true;
                    col.alignment = parseAlignment(jsonUnescape(al));
                }
                col.ninePatch = jsonSv(st, co, "ninepatch");
                col.padding = parseMarginsJson(co.get("padding"));
                const std::string bgHex = jsonStr(co, "background", "");
                if (!bgHex.empty()) col.background = Color::fromHex(bgHex);
                col.cardType = jsonSv(st, co, "card_type", "spacer");
                col.cardParams = internParams(st, co.get("card_params"));
                columns.push_back(col);
            });
            row.columns = ConfigStorage::keep(st.store.columns, std::move(columns));
        }
        rows.push_back(row);
    });
    return ConfigStorage::keep(st.store.rows, std::move(rows));
}

static void parseNodeExporters(const json::Value &ne, std::vector<NodeExporterTarget> &out) {
    if (!ne.valid()) return;
    auto pushUrlArray = [](const json::Value &arr, std::vector<std::string> &dst) {
        arr.forEachItem([&](const json::Value &it) {
            if (it.isString()) {
                std::string s = jsonUnescape(it);
                if (!s.empty()) dst.push_back(std::move(s));
            }
        });
    };

    if (ne.isArray()) {
        NodeExporterTarget t;
        t.name = "default";
        pushUrlArray(ne, t.urls);
        if (!t.urls.empty()) out.push_back(std::move(t));
        return;
    }

    if (!ne.isObject()) return;

    auto parseTargetOpts = [](const json::Value &obj, NodeExporterTarget &t) {
        t.pollMs = std::max(250, jsonInt(obj, "poll_ms", 2000));
        const int inact = jsonInt(obj, "inactive_poll_ms", 0);
        t.inactivePollMs = (inact <= 0) ? 0 : std::max(250, inact);
        t.collectFilter = jsonBool(obj, "collect_filter", true);
        t.tlsVerify = jsonBool(obj, "tls_verify", true);
        if (const json::Value f = obj.get("cpu_freq_ghz"); f.isNumber() && f.number() > 0.0) {
            t.cpuFreqGhz = f.number();
        }
        if (const json::Value b = obj.get("load_baseline"); b.isNumber() && b.number() > 0.0) {
            t.loadBaseline = b.number();
        }
        if (const json::Value ig = obj.get("systemd_ignore"); ig.isArray()) {
            ig.forEachItem([&](const json::Value &it) {
                if (it.isString()) {
                    std::string s = jsonUnescape(it);
                    if (!s.empty()) t.systemdIgnore.push_back(std::move(s));
                }
            });
        }
    };

    // Legacy object form: { "poll_ms": 2000, "urls": [...] }
    const json::Value legacyUrls = ne.get("urls");
    if (legacyUrls.isArray()) {
        NodeExporterTarget t;
        t.name = "default";
        parseTargetOpts(ne, t);
        pushUrlArray(legacyUrls, t.urls);
        if (!t.urls.empty()) out.push_back(std::move(t));
        return;
    }

    // Named map form: { "pc": "http://...", "nas": { "urls": [...], "poll_ms": 2000 } }
    ne.forEachMember([&](const json::Value &k, const json::Value &child) {
        NodeExporterTarget t;
        t.name = jsonUnescape(k);
        if (child.isString()) {
            std::string s = jsonUnescape(child);
            if (!s.empty()) t.urls.push_back(std::move(s));
        } else if (child.isArray()) {
            pushUrlArray(child, t.urls);
        } else if (child.isObject()) {
            parseTargetOpts(child, t);
            const std::string singleUrl = jsonStr(child, "url");
            if (!singleUrl.empty()) t.urls.push_back(singleUrl);
            const json::Value arr = child.get("urls");
            if (arr.isArray()) pushUrlArray(arr, t.urls);
        }
        if (!t.urls.empty()) out.push_back(std::move(t));
    });
}

bool DashboardConfig::loadFromJson(const char *jsonData, size_t jsonLen, DashboardConfig &out, std::string *error) {
    const json::Value root = (jsonData && jsonLen > 0) ? json::parse(std::string_view(jsonData, jsonLen)) : json::Value{};
    if (!root.isObject()) {
        if (error) *error = "Invalid JSON root object";
        return false;
    }

    DashboardConfig cfg;
    const json::Value po = root.get("plugin");
    if (po.isObject()) {
        cfg.pluginId = jsonStr(po, "id", cfg.pluginId);
        cfg.pluginName = jsonStr(po, "name", cfg.pluginName);
    }

    cfg.hostname = jsonStr(root, "hostname");
    cfg.refreshMs = std::max(100, jsonInt(root, "refresh_ms", 1000));

    const json::Value to = root.get("theme");
    if (to.isObject()) {
        if (auto s = jsonStr(to, "background"); !s.empty()) cfg.theme.background = Color::fromHex(s, cfg.theme.background);
        if (auto s = jsonStr(to, "foreground"); !s.empty()) cfg.theme.foreground = Color::fromHex(s, cfg.theme.foreground);
        if (auto s = jsonStr(to, "muted"); !s.empty()) cfg.theme.muted = Color::fromHex(s, cfg.theme.muted);
        if (auto s = jsonStr(to, "accent"); !s.empty()) cfg.theme.accent = Color::fromHex(s, cfg.theme.accent);
        cfg.theme.fontFamily = jsonStr(to, "font_family", cfg.theme.fontFamily);
        cfg.theme.fontSize = jsonInt(to, "font_size", cfg.theme.fontSize);
        cfg.theme.outerMargin = jsonInt(to, "outer_margin", cfg.theme.outerMargin);
        cfg.theme.rowGap = jsonInt(to, "row_gap", cfg.theme.rowGap);
        cfg.theme.defaultNinePatch = jsonStr(to, "default_ninepatch", cfg.theme.defaultNinePatch);
        cfg.theme.barStyle = jsonStr(to, "bar_style", cfg.theme.barStyle);
        cfg.theme.barHeight = jsonInt(to, "bar_height", cfg.theme.barHeight);
    }

    const json::Value ha = root.get("home_assistant");
    if (ha.isObject()) {
        cfg.homeAssistant.url = jsonStr(ha, "url");
        cfg.homeAssistant.tlsVerify = jsonBool(ha, "tls_verify", true);
        cfg.homeAssistant.token = jsonStr(ha, "token");
        cfg.homeAssistant.tokenEnv = jsonStr(ha, "token_env", cfg.homeAssistant.tokenEnv);
        cfg.homeAssistant.tokenFile = jsonStr(ha, "token_file", cfg.homeAssistant.tokenFile);
    }

    parseNodeExporters(root.get("node_exporters"), cfg.nodeExporters);

    // Only a config with a page tree gets storage: a generated config's settings JSON has none.
    const json::Value pagesArr = root.get("pages");
    const json::Value rowsArr = pagesArr.isArray() ? json::Value{} : root.get("rows");
    if (pagesArr.isArray() || rowsArr.isArray()) {
        auto store = std::make_shared<ConfigStorage>();
        PageParser st{*store, {}, {}};
        if (pagesArr.isArray()) {
            pagesArr.forEachItem([&](const json::Value &pObj) {
                if (!pObj.isObject()) return;
                PageConfig page;
                page.name = jsonSv(st, pObj, "name", "Page");
                const int pr = jsonInt(pObj, "refresh_ms", 0);
                page.refreshMs = (pr > 0) ? std::max(100, pr) : 0;
                page.tapAction = jsonSv(st, pObj, "tap_action");
                page.fullscreen = jsonBool(pObj, "fullscreen", false);
                page.rows = parseRows(st, pObj.get("rows"));
                store->pages.push_back(page);
            });
        } else {
            PageConfig page;
            page.name = "Main";
            page.rows = parseRows(st, rowsArr);
            store->pages.push_back(page);
        }
        store->pages.shrink_to_fit();
        cfg.pages = Span<PageConfig>(store->pages.data(), store->pages.size());
        cfg.storage = std::move(store);
    }

    out = std::move(cfg);
    return true;
}

bool DashboardConfig::loadFromJson(const std::string &jsonText, DashboardConfig &out, std::string *error) {
    return loadFromJson(jsonText.data(), jsonText.size(), out, error);
}

bool DashboardConfig::loadGenerated(const GeneratedDashboard &gen, DashboardConfig &out, std::string *error) {
    DashboardConfig cfg;
    if (!loadFromJson(gen.settingsJson, gen.settingsLen, cfg, error)) return false;
    // cfggen strips "pages"/"rows" from the settings, so normally no storage was made.
    cfg.pages = gen.pages;
    cfg.storage.reset();
    out = std::move(cfg);
    return true;
}

bool DashboardConfig::loadFromFile(const std::string &path, DashboardConfig &out, std::string *error) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        if (error) *error = "Failed to open config: " + path;
        return false;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return loadFromJson(ss.str(), out, error);
}

std::vector<std::string> extractWatchedEntities(const DashboardConfig &config) {
    std::unordered_set<std::string> set;
    for (const auto &page : config.pages) {
        for (const auto &row : page.rows) {
            for (const auto &col : row.columns) {
                auto addIf = [&](std::string s) {
                    if (!s.empty()) set.insert(std::move(s));
                };
                addIf(col.cardParams.getString("entity"));
                addIf(col.cardParams.getString("condition_entity"));
            }
        }
    }
    return std::vector<std::string>(set.begin(), set.end());
}

}  // namespace yad
