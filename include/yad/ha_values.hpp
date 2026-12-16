#pragma once

// Home Assistant text values as numbers, so the snapshot holds no strings.
//
// HaProtocol converts each watched entity at ingest:
//   - "ha.<entity>": a number ("21.5"), a bool ("on"/"off", "true"/"false"), or an empty value
//     (present, but "unavailable", "unknown" or other text);
//   - "ha.<entity>.condition": the weather condition code when the state is one ("sunny");
//   - "ha.<entity>.<attribute>": numeric and boolean attributes as they are, unit attributes
//     ("unit_of_measurement", "temperature_unit", ...) as a unit code; other text is dropped.

#include <string_view>

namespace yad {

// Home Assistant's weather conditions; 0 = none.
enum class WeatherCondition : int {
    None = 0,
    ClearNight,
    Cloudy,
    Exceptional,
    Fog,
    Hail,
    Lightning,
    LightningRainy,
    PartlyCloudy,
    Pouring,
    Rainy,
    Snowy,
    SnowyRainy,
    Sunny,
    Windy,
    WindyVariant,
};

WeatherCondition weatherConditionFromText(std::string_view text);

// Units of measurement: code 0 = none or unknown. Codes are only stable within one build.
int haUnitCode(std::string_view text);
// "" for 0 or an unknown code.
const char *haUnitText(int code);
// True for attribute names that hold a unit ("unit_of_measurement", "temperature_unit", ...).
bool isHaUnitAttribute(std::string_view name);

}  // namespace yad
