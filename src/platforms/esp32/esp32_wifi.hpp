#pragma once

// Shared Wi-Fi station + SNTP bring-up for the ESP32 apps: NVS, netif, hostname, strongest-AP
// all-channel scan, power save off, automatic reconnect, and failover between up to two networks
// (after `failsBeforeSwitch` failed attempts on one network, switch to the other and alternate).

#include <cstdint>
#include <string>
#include <vector>

namespace yad {
namespace esp32wifi {

struct Network {
    std::string ssid;
    std::string password;  // empty => open network
};

struct Options {
    std::string hostname;           // DHCP hostname; empty keeps the default
    std::vector<Network> networks;  // tried in order; entries with an empty SSID are ignored
    std::string ntpServer = "pool.ntp.org";
    std::string tz;                 // POSIX TZ string; empty leaves TZ alone
    int failsBeforeSwitch = 3;
    std::string logTag = "yad_wifi";
};

// Starts Wi-Fi (non-blocking) and SNTP on the first IP. Call once from app_main.
void start(const Options &opts);

bool hasIp();
// SSID currently being used / tried ("" before start()).
const char *currentSsid();

// The connection's signal and access point, for diagnostics; false while not connected.
struct Link {
    int rssi = 0;
    uint8_t channel = 0;
    uint8_t bssid[6] = {};
};
bool link(Link &out);

}  // namespace esp32wifi
}  // namespace yad
