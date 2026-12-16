#include "yad/ha_values.hpp"

namespace yad {

namespace {

struct ConditionName {
    const char *text;
    WeatherCondition cond;
};

constexpr ConditionName kConditions[] = {
    {"clear-night", WeatherCondition::ClearNight},
    {"cloudy", WeatherCondition::Cloudy},
    {"exceptional", WeatherCondition::Exceptional},
    {"fog", WeatherCondition::Fog},
    {"hail", WeatherCondition::Hail},
    {"lightning", WeatherCondition::Lightning},
    {"lightning-rainy", WeatherCondition::LightningRainy},
    {"partlycloudy", WeatherCondition::PartlyCloudy},
    {"pouring", WeatherCondition::Pouring},
    {"rainy", WeatherCondition::Rainy},
    {"snowy", WeatherCondition::Snowy},
    {"snowy-rainy", WeatherCondition::SnowyRainy},
    {"sunny", WeatherCondition::Sunny},
    {"windy", WeatherCondition::Windy},
    {"windy-variant", WeatherCondition::WindyVariant},
};

// Home Assistant's common units; index + 1 is the code.
constexpr const char *kUnits[] = {
    "\xC2\xB0" "C", "\xC2\xB0" "F", "K", "%", "\xC2\xB0",
    "W", "kW", "Wh", "kWh", "MWh", "V", "mV", "A", "mA", "VA", "var", "Hz",
    "lx", "ppm", "ppb", "\xC2\xB5" "g/m\xC2\xB3", "mg/m\xC2\xB3",
    "hPa", "mbar", "Pa", "kPa", "bar", "inHg", "psi", "mmHg",
    "mm", "cm", "m", "km", "in", "ft", "mi",
    "mm/h", "in/h", "mm/d", "km/h", "m/s", "mph", "kn", "ft/s",
    "L", "mL", "m\xC2\xB3", "ft\xC2\xB3", "gal", "L/min", "m\xC2\xB3/h",
    "dB", "dBm", "dBA",
    "s", "ms", "min", "h", "d",
    "B", "kB", "MB", "GB", "TB", "kB/s", "MB/s", "bit/s", "kbit/s", "Mbit/s", "Gbit/s",
    "g", "kg", "lb", "W/m\xC2\xB2", "UV index", "rpm",
};

constexpr int kUnitCount = static_cast<int>(sizeof(kUnits) / sizeof(kUnits[0]));

bool endsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

}  // namespace

WeatherCondition weatherConditionFromText(std::string_view text) {
    for (const auto &c : kConditions) {
        if (text == c.text) return c.cond;
    }
    return WeatherCondition::None;
}

int haUnitCode(std::string_view text) {
    if (text == "\xC2\xB5g/m3") text = "\xC2\xB5" "g/m\xC2\xB3";  // older integrations
    for (int i = 0; i < kUnitCount; ++i) {
        if (text == kUnits[i]) return i + 1;
    }
    return 0;
}

const char *haUnitText(int code) { return (code >= 1 && code <= kUnitCount) ? kUnits[code - 1] : ""; }

bool isHaUnitAttribute(std::string_view name) { return name == "unit_of_measurement" || endsWith(name, "_unit"); }

}  // namespace yad
