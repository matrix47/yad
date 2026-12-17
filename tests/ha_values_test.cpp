// Home Assistant states become numbers, bools and codes at ingest (yad/ha_values.hpp): the
// snapshot holds no text.

#include "yad/ha_values.hpp"
#include "yad/providers.hpp"

#include <cstdio>
#include <string_view>
#include <string>
#include <vector>

using namespace yad;

static int g_failures = 0;

static void fail(const std::string &what) {
    std::printf("FAIL %s\n", what.c_str());
    ++g_failures;
}

static void expectNum(const Snapshot &s, const std::string &key, double want) {
    const SnapshotValue *v = s.find(key);
    if (!v || v->type != SnapshotValue::Type::Double || v->dVal != want) fail(key + " is not " + std::to_string(want));
}

static void expectBool(const Snapshot &s, const std::string &key, bool want) {
    const SnapshotValue *v = s.find(key);
    if (!v || v->type != SnapshotValue::Type::Bool || v->bVal != want) fail(key + " is not " + (want ? "true" : "false"));
}

static void expectEmpty(const Snapshot &s, const std::string &key) {
    const SnapshotValue *v = s.find(key);
    if (!v || v->type != SnapshotValue::Type::None) fail(key + " is not an empty value");
}

static void expectMissing(const Snapshot &s, const std::string &key) {
    if (s.contains(key)) fail(key + " should not be in the snapshot");
}

int main() {
    HaProtocol ha;
    ha.configure("token", {"weather.home", "binary_sensor.ping_asrock", "sensor.office_temp",
                           "sensor.dead", "person.someone", "sensor.outside_f"});
    std::vector<std::string> out;
    auto send = [&](std::string_view m) { out.emplace_back(m); };
    ha.onTextMessage(R"({"type":"auth_required"})", send);
    if (out.size() != 1 || out[0] != R"({"type":"auth","access_token":"token"})") fail("auth reply");
    ha.onTextMessage(R"({"type":"auth_ok"})", send);
    if (out.size() != 2 ||
        out[1] != R"({"id":1,"type":"subscribe_entities","entity_ids":["binary_sensor.ping_asrock","person.someone",)"
                  R"("sensor.dead","sensor.office_temp","sensor.outside_f","weather.home"]})") {
        fail("subscribe_entities request: " + (out.size() > 1 ? out[1] : std::string("none")));
    }
    // subscribe_entities is the first request after auth: id 1.
    ha.onTextMessage(R"({"type":"event","id":1,"event":{"a":{
        "weather.home":{"s":"partlycloudy","a":{"temperature":3.2,"temperature_unit":"°C","humidity":81,
                        "friendly_name":"Home","attribution":"Data from somewhere","forecast":[]}},
        "binary_sensor.ping_asrock":{"s":"on","a":{"device_class":"connectivity","round_trip_time_avg":0.4}},
        "sensor.office_temp":{"s":"21.5","a":{"unit_of_measurement":"°C","state_class":"measurement"}},
        "sensor.dead":{"s":"unavailable","a":{}},
        "person.someone":{"s":"home","a":{"latitude":1.5}},
        "sensor.outside_f":{"s":" 41 ","a":{"unit_of_measurement":"°F"}}}}})",
                    send);

    Snapshot s;
    ha.mergeIntoSnapshot(s);
    expectBool(s, "ha._connected", true);
    expectEmpty(s, "ha.weather.home");
    expectNum(s, "ha.weather.home.condition", static_cast<double>(WeatherCondition::PartlyCloudy));
    expectNum(s, "ha.weather.home.temperature", 3.2);
    expectNum(s, "ha.weather.home.temperature_unit", haUnitCode("°C"));
    expectNum(s, "ha.weather.home.humidity", 81);
    expectMissing(s, "ha.weather.home.friendly_name");
    expectMissing(s, "ha.weather.home.attribution");
    expectBool(s, "ha.binary_sensor.ping_asrock", true);
    expectMissing(s, "ha.binary_sensor.ping_asrock.device_class");
    expectNum(s, "ha.binary_sensor.ping_asrock.round_trip_time_avg", 0.4);
    expectNum(s, "ha.sensor.office_temp", 21.5);
    expectNum(s, "ha.sensor.office_temp.unit_of_measurement", haUnitCode("°C"));
    expectEmpty(s, "ha.sensor.dead");
    expectEmpty(s, "ha.person.someone");
    expectMissing(s, "ha.person.someone.condition");
    expectNum(s, "ha.sensor.outside_f", 41);
    expectNum(s, "ha.sensor.outside_f.unit_of_measurement", haUnitCode("°F"));

    // A change: the weather turns to rain, the host goes down, the sensor comes back.
    ha.onTextMessage(R"({"type":"event","id":1,"event":{"c":{
        "weather.home":{"+":{"s":"rainy"}},
        "binary_sensor.ping_asrock":{"+":{"s":"off"}},
        "sensor.dead":{"+":{"s":"7"}}}}})",
                    send);
    ha.onTextMessage(R"({"type":"event","id":1,"event":{"c":{"person.someone":{"+":{"s":"not_home"}}}}})", send);
    Snapshot s2;
    ha.mergeIntoSnapshot(s2);
    expectNum(s2, "ha.weather.home.condition", static_cast<double>(WeatherCondition::Rainy));
    expectBool(s2, "ha.binary_sensor.ping_asrock", false);
    expectNum(s2, "ha.sensor.dead", 7);
    // The weather entity's state stops being a condition: its code goes too.
    ha.onTextMessage(R"({"type":"event","id":1,"event":{"c":{"weather.home":{"+":{"s":"unavailable"}}}}})", send);
    Snapshot s3;
    ha.mergeIntoSnapshot(s3);
    expectEmpty(s3, "ha.weather.home");
    expectMissing(s3, "ha.weather.home.condition");

    // Escaped text decodes ("\u00b0C" is °C); an entity that is not watched is ignored.
    ha.onTextMessage(R"({"type":"event","id":1,"event":{"c":{"sensor.office_temp":{"+":{"s":"22.5",)"
                     R"("a":{"unit_of_measurement":"\u00b0C"}}},"sensor.other":{"+":{"s":"1"}}}}})",
                     send);
    Snapshot s4;
    ha.mergeIntoSnapshot(s4);
    expectNum(s4, "ha.sensor.office_temp", 22.5);
    expectNum(s4, "ha.sensor.office_temp.unit_of_measurement", haUnitCode("°C"));
    expectMissing(s4, "ha.sensor.other");
    // Malformed JSON changes nothing.
    if (ha.onTextMessage(R"({"type":"event","id":1,"event":{"c":{"sensor.dead":{"+":{"s":"8"}}})", send)) {
        fail("malformed message applied");
    }

    // Without watched entities: get_states and state_changed events (the legacy API).
    HaProtocol legacy;
    legacy.configure("t\"k", {});
    out.clear();
    legacy.onTextMessage(R"({"type":"auth_required"})", send);
    if (out.size() != 1 || out[0] != R"({"type":"auth","access_token":"t\"k"})") fail("auth token escaped");
    legacy.onTextMessage(R"({"type":"auth_ok"})", send);
    if (out.size() != 3 || out[1] != R"({"id":1,"type":"get_states"})" ||
        out[2] != R"({"id":2,"type":"subscribe_events","event_type":"state_changed"})") {
        fail("legacy requests");
    }
    legacy.onTextMessage(R"({"id":1,"type":"result","success":true,"result":[
        {"entity_id":"sensor.a","state":"3","attributes":{"unit_of_measurement":"W"}},
        {"entity_id":"switch.b","state":"on","attributes":{}}]})",
                         send);
    legacy.onTextMessage(R"({"id":2,"type":"event","event":{"event_type":"state_changed",
        "data":{"entity_id":"sensor.a","new_state":{"entity_id":"sensor.a","state":"4.5","attributes":{}}}}})",
                         send);
    Snapshot s5;
    legacy.mergeIntoSnapshot(s5);
    expectNum(s5, "ha.sensor.a", 4.5);
    expectNum(s5, "ha.sensor.a.unit_of_measurement", haUnitCode("W"));
    expectBool(s5, "ha.switch.b", true);

    HaProtocol bad;
    bad.configure("x", {"a.b"});
    bad.onTextMessage(R"({"type":"auth_invalid","message":"Invalid access token or password"})", send);
    if (!bad.authFailed() || std::string(bad.lastError()) != "Invalid access token or password") fail("auth_invalid");

    s3.forEach([&](std::string_view key, const SnapshotValue &) {
        if (key.find("friendly_name") != std::string_view::npos) fail("text attribute kept: " + std::string(key));
    });

    if (weatherConditionFromText("clear-night") != WeatherCondition::ClearNight) fail("clear-night");
    if (weatherConditionFromText("home") != WeatherCondition::None) fail("home is no condition");
    if (std::string(haUnitText(haUnitCode("kWh"))) != "kWh") fail("kWh round trip");
    if (haUnitCode("furlongs") != 0 || std::string(haUnitText(0)) != "") fail("unknown unit");
    if (haUnitCode("µg/m3") != haUnitCode("µg/m³")) fail("µg/m3 alias");
    if (!isHaUnitAttribute("unit_of_measurement") || !isHaUnitAttribute("wind_speed_unit") ||
        isHaUnitAttribute("friendly_name")) {
        fail("unit attribute names");
    }

    if (g_failures == 0) std::printf("ha_values: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
