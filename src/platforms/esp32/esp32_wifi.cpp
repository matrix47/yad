#include "esp32_wifi.hpp"

#ifdef ESP_PLATFORM
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace yad {
namespace esp32wifi {

namespace {
Options s_opts;
std::vector<Network> s_nets;
int s_net = 0;
int s_fails = 0;
bool s_sntpStarted = false;
std::atomic<bool> s_hasIp{false};
// The access point of the current connection, from its connect and channel-change events (asking
// the driver for the AP record allocates). Written by the event task, read by link(): under
// s_linkLock.
portMUX_TYPE s_linkLock = portMUX_INITIALIZER_UNLOCKED;
uint8_t s_bssid[6] = {};
uint8_t s_channel = 0;

const char *tag() { return s_opts.logTag.c_str(); }

void applyNetwork(int idx) {
    const Network &n = s_nets[idx];
    wifi_config_t cfg = {};
    std::strncpy(reinterpret_cast<char *>(cfg.sta.ssid), n.ssid.c_str(), sizeof(cfg.sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char *>(cfg.sta.password), n.password.c_str(), sizeof(cfg.sta.password) - 1);
    cfg.sta.threshold.authmode = n.password.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    // Several APs may broadcast the SSID. The default fast scan joins the first match it hears;
    // scan every channel and take the strongest instead (costs ~2 s per attempt).
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
}

void onEvent(void * /*arg*/, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        const auto *ev = static_cast<const wifi_event_sta_connected_t *>(data);
        if (ev) {
            portENTER_CRITICAL(&s_linkLock);
            std::memcpy(s_bssid, ev->bssid, sizeof(s_bssid));
            s_channel = ev->channel;
            portEXIT_CRITICAL(&s_linkLock);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_HOME_CHANNEL_CHANGE) {
        // The AP moved and the driver followed it (channel switch announcement): still connected.
        const auto *ev = static_cast<const wifi_event_home_channel_change_t *>(data);
        if (ev) {
            portENTER_CRITICAL(&s_linkLock);
            s_channel = ev->new_chan;
            portEXIT_CRITICAL(&s_linkLock);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_hasIp = false;
        const auto *dc = static_cast<const wifi_event_sta_disconnected_t *>(data);
        ++s_fails;
        ESP_LOGW(tag(), "Wi-Fi \"%s\" disconnected (reason %d, rssi %d, attempt %d); reconnecting...",
                 s_nets[s_net].ssid.c_str(), dc ? static_cast<int>(dc->reason) : -1,
                 dc ? static_cast<int>(dc->rssi) : 0, s_fails);
        if (s_nets.size() > 1 && s_fails >= s_opts.failsBeforeSwitch) {
            s_net = (s_net + 1) % static_cast<int>(s_nets.size());
            s_fails = 0;
            ESP_LOGW(tag(), "Wi-Fi: switching to \"%s\"", s_nets[s_net].ssid.c_str());
            applyNetwork(s_net);
        }
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const auto *ev = static_cast<const ip_event_got_ip_t *>(data);
        s_hasIp = true;
        s_fails = 0;
        ESP_LOGI(tag(), "Wi-Fi IP: " IPSTR " on \"%s\"", IP2STR(&ev->ip_info.ip), s_nets[s_net].ssid.c_str());
        if (!s_sntpStarted) {
            esp_sntp_config_t sntpCfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(s_opts.ntpServer.c_str());
            if (esp_netif_sntp_init(&sntpCfg) == ESP_OK) {
                s_sntpStarted = true;
                ESP_LOGI(tag(), "SNTP started (%s)", s_opts.ntpServer.c_str());
            }
        }
    }
}
}  // namespace

void start(const Options &opts) {
    s_opts = opts;
    s_nets.clear();
    for (const auto &n : opts.networks) {
        if (!n.ssid.empty() && n.ssid != "my-ssid") s_nets.push_back(n);
    }

    if (!s_opts.tz.empty()) {
        setenv("TZ", s_opts.tz.c_str(), 1);
        tzset();
    }

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    if (sta != nullptr && !s_opts.hostname.empty()) {
        ESP_ERROR_CHECK(esp_netif_set_hostname(sta, s_opts.hostname.c_str()));
        ESP_LOGI(tag(), "Hostname set to: %s", s_opts.hostname.c_str());
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &onEvent, nullptr, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &onEvent, nullptr, nullptr));

    if (s_nets.empty()) {
        ESP_LOGW(tag(), "Wi-Fi SSID is not configured; set it in `idf.py menuconfig`");
        return;
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    applyNetwork(0);
    ESP_ERROR_CHECK(esp_wifi_start());
    // USB-powered displays: modem power save delays DNS/HTTP polls until DTIM beacons.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    if (s_nets.size() > 1) {
        ESP_LOGI(tag(), "Wi-Fi: \"%s\", fallback \"%s\"", s_nets[0].ssid.c_str(), s_nets[1].ssid.c_str());
    }
}

bool hasIp() { return s_hasIp; }

const char *currentSsid() { return s_nets.empty() ? "" : s_nets[s_net].ssid.c_str(); }

bool link(Link &out) {
    out = Link{};
    if (!s_hasIp) return false;
    int rssi = 0;
    if (esp_wifi_sta_get_rssi(&rssi) == ESP_OK) out.rssi = rssi;
    portENTER_CRITICAL(&s_linkLock);
    out.channel = s_channel;
    std::memcpy(out.bssid, s_bssid, sizeof(out.bssid));
    portEXIT_CRITICAL(&s_linkLock);
    return true;
}

}  // namespace esp32wifi
}  // namespace yad
#endif
