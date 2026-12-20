#include "esp32_platform.hpp"

#ifdef ESP_PLATFORM
#include "yad/net_proto.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <sys/time.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_tls.h>
#if __has_include("esp_crt_bundle.h")
#include <esp_crt_bundle.h>
#endif
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <fstream>
#include <lwip/inet.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <sstream>
#include <string_view>

namespace yad {

namespace {

static uint64_t monoMs() {
    return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

constexpr size_t kHostMax = 96;  // host names longer than this fail DNS

struct DnsCacheEntry {
    char host[kHostMax] = {};  // "" = free
    uint32_t ipAddr = 0;  // IPv4 s_addr (network byte order)
    uint64_t expireMs = 0;
    uint64_t usedMs = 0;  // last lookup; the oldest entry is reused when the table is full
    bool ok = false;
    bool inflight = false;
};

struct DnsReq {
    char host[kHostMax];
};

// A fixed table: one entry per host the dashboard talks to.
constexpr size_t kDnsEntries = 24;

static portMUX_TYPE s_dnsInitMux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_dnsMutex = nullptr;
static QueueHandle_t s_dnsQueue = nullptr;
static DnsCacheEntry s_dnsCache[kDnsEntries];

// The host's entry (with s_dnsMutex held); with create, a free or the least recently used one
// (not in flight) is taken for it. nullptr when there is none.
static DnsCacheEntry *dnsEntry(std::string_view host, bool create) {
    return hostTableEntry(s_dnsCache, host, create);
}

static void dnsWorkerTask(void * /*arg*/) {
    DnsReq req{};
    while (true) {
        if (xQueueReceive(s_dnsQueue, &req, portMAX_DELAY) != pdTRUE) continue;

        struct addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo *res = nullptr;
        uint32_t resolvedIp = 0;
        bool ok = false;
        if (lwip_getaddrinfo(req.host, nullptr, &hints, &res) == 0 && res != nullptr) {
            if (res->ai_family == AF_INET && res->ai_addr != nullptr) {
                const auto *sin = reinterpret_cast<const struct sockaddr_in *>(res->ai_addr);
                resolvedIp = sin->sin_addr.s_addr;
                ok = (resolvedIp != 0);
            }
            lwip_freeaddrinfo(res);
        }

        const uint64_t now = monoMs();
        xSemaphoreTake(s_dnsMutex, portMAX_DELAY);
        if (DnsCacheEntry *entry = dnsEntry(req.host, false)) {
            entry->ipAddr = resolvedIp;
            entry->ok = ok;
            entry->expireMs = now + (ok ? 300000ULL : 3000ULL);
            entry->inflight = false;
        }
        xSemaphoreGive(s_dnsMutex);
    }
}

// The worker and its queue, started on first use. Ready, Starting (another task is starting them:
// ask again) or Failed (out of memory; a later call tries again).
enum class DnsInit { Ready, Starting, Failed };
static DnsInit ensureDnsResolver() {
    static bool s_starting = false;
    portENTER_CRITICAL(&s_dnsInitMux);
    const bool ready = s_dnsMutex != nullptr;
    const bool claimed = !ready && !s_starting;
    if (claimed) s_starting = true;
    portEXIT_CRITICAL(&s_dnsInitMux);
    if (ready) return DnsInit::Ready;
    if (!claimed) return DnsInit::Starting;

    SemaphoreHandle_t mtx = xSemaphoreCreateMutex();
    QueueHandle_t q = xQueueCreate(16, sizeof(DnsReq));
    bool ok = mtx && q;
    if (ok) {
        s_dnsQueue = q;  // the worker's queue, before it starts
        ok = xTaskCreate(dnsWorkerTask, "yad_dns", 4096, nullptr, 3, nullptr) == pdPASS;
        if (!ok) s_dnsQueue = nullptr;
    }
    if (!ok) {
        if (mtx) vSemaphoreDelete(mtx);
        if (q) vQueueDelete(q);
    }
    portENTER_CRITICAL(&s_dnsInitMux);
    if (ok) s_dnsMutex = mtx;  // published last: lookups use the resolver from here on
    s_starting = false;
    portEXIT_CRITICAL(&s_dnsInitMux);
    return ok ? DnsInit::Ready : DnsInit::Failed;
}

// Non-blocking lookup: sets done=true if resolved or negative-cached; done=false if queued async.
// host is NUL-terminated.
static void dnsLookupAsync(const char *host, bool enqueueIfNeeded, uint32_t &outIp, bool &outDone) {
    outIp = 0;
    outDone = false;

    struct in_addr lit{};
    if (inet_aton(host, &lit) != 0) {
        outIp = lit.s_addr;
        outDone = true;
        return;
    }
    const size_t len = std::strlen(host);
    if (len == 0 || len >= kHostMax) {
        outDone = true;
        return;
    }

    switch (ensureDnsResolver()) {
        case DnsInit::Ready: break;
        case DnsInit::Starting: return;  // asked again on the next poll
        case DnsInit::Failed: outDone = true; return;  // no resolver: a failed lookup
    }
    const uint64_t now = monoMs();

    xSemaphoreTake(s_dnsMutex, portMAX_DELAY);
    DnsCacheEntry *entry = dnsEntry(host, true);
    if (!entry) {  // every entry is being looked up: try again on the next poll
        xSemaphoreGive(s_dnsMutex);
        return;
    }
    entry->usedMs = now;
    if (!entry->inflight && now < entry->expireMs) {
        outIp = entry->ok ? entry->ipAddr : 0;
        outDone = true;
        xSemaphoreGive(s_dnsMutex);
        return;
    }
    if (!entry->inflight && enqueueIfNeeded) {
        DnsReq req{};
        std::memcpy(req.host, host, len);
        if (xQueueSend(s_dnsQueue, &req, 0) == pdTRUE) {
            entry->inflight = true;
        } else {
            // Queue full; fail fast without blocking UI
            outDone = true;
        }
    }
    xSemaphoreGive(s_dnsMutex);
}

static void dnsInvalidate(const char *host) {
    if (!s_dnsMutex) return;
    xSemaphoreTake(s_dnsMutex, portMAX_DELAY);
    DnsCacheEntry *entry = dnsEntry(host, false);
    if (entry && !entry->inflight) entry->expireMs = 0;
    xSemaphoreGive(s_dnsMutex);
}

class EspTcpTlsStream : public ITcpTlsStream {
public:
    ~EspTcpTlsStream() override { close(); }

    bool beginConnect(std::string_view host, uint16_t port, bool useTls, bool tlsVerify) override {
        close();
        err_ = "";
        if (host.size() >= sizeof(host_)) {
            err_ = "host name too long";
            state_ = State::Error;
            return false;
        }
        host.copy(host_, host.size());
        host_[host.size()] = '\0';
        resolvedIpStr_[0] = '\0';
        port_ = port;
        useTls_ = useTls;
        tlsVerify_ = tlsVerify;
        resolving_ = false;
        connectDeadlineMs_ = monoMs() + 6000ULL;

        // Always resolve hostname via non-blocking yad_dns worker first (even for TLS!),
        // otherwise esp_tls_conn_new_async blocks app_main inside synchronous getaddrinfo().
        uint32_t ipAddr = 0;
        bool dnsDone = false;
        dnsLookupAsync(host_, true, ipAddr, dnsDone);
        if (!dnsDone) {
            resolving_ = true;
            state_ = State::Connecting;
            return true;
        }
        if (ipAddr == 0) {
            err_ = "DNS failed";
            state_ = State::Error;
            return false;
        }
        return startConnectWithIp(ipAddr);
    }

    State pollConnect() override {
        if (state_ == State::Open || state_ == State::Error || state_ == State::Idle) return state_;
        if (monoMs() >= connectDeadlineMs_) {
            err_ = resolving_ ? "DNS timeout" : (useTls_ ? "TLS timeout" : "TCP connect timeout");
            close();
            state_ = State::Error;
            return state_;
        }

        if (resolving_) {
            uint32_t ipAddr = 0;
            bool dnsDone = false;
            dnsLookupAsync(host_, true, ipAddr, dnsDone);
            if (!dnsDone) return state_;
            resolving_ = false;
            if (ipAddr == 0) {
                err_ = "DNS failed";
                state_ = State::Error;
                return state_;
            }
            if (!startConnectWithIp(ipAddr)) {
                return state_;
            }
            if (state_ == State::Open || useTls_) return state_;
        }

        if (useTls_) {
            esp_tls_cfg_t cfg = makeTlsConfig(tlsVerify_, host_);
            const char *target = resolvedIpStr_[0] == '\0' ? host_ : resolvedIpStr_;
            const int rc = esp_tls_conn_new_async(target, static_cast<int>(std::strlen(target)),
                                                  port_, &cfg, tls_);
            if (rc == 1) state_ = State::Open;
            else if (rc < 0) {
                err_ = "esp_tls handshake failed";
                close();
                state_ = State::Error;
            }
            return state_;
        }

        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(sock_, &wfds);
        struct timeval tv{0, 0};
        if (lwip_select(sock_ + 1, nullptr, &wfds, nullptr, &tv) > 0) {
            int soErr = 0;
            socklen_t len = sizeof(soErr);
            if (lwip_getsockopt(sock_, SOL_SOCKET, SO_ERROR, &soErr, &len) == 0 && soErr == 0) {
                state_ = State::Open;
            } else {
                std::snprintf(errBuf_, sizeof(errBuf_), "TCP SO_ERROR=%d", soErr);
                err_ = errBuf_;
                close();
                state_ = State::Error;
            }
        }
        return state_;
    }

    int read(uint8_t *buf, size_t maxLen) override {
        if (state_ != State::Open) return -1;
        if (useTls_) {
            const ssize_t n = esp_tls_conn_read(tls_, buf, maxLen);
            if (n > 0) return static_cast<int>(n);
            if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) return 0;
            return -1;
        }
        const int n = lwip_recv(sock_, buf, maxLen, MSG_DONTWAIT);
        if (n > 0) return n;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        return -1;
    }

    int write(const uint8_t *buf, size_t len) override {
        if (state_ != State::Open) return -1;
        if (len == 0) return 0;
        if (useTls_) {
            const ssize_t n = esp_tls_conn_write(tls_, buf, len);
            if (n >= 0) return static_cast<int>(n);
            if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) return 0;
            return -1;
        }
        const int n = lwip_send(sock_, buf, len, 0);
        if (n >= 0) return n;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return -1;
    }

    void close() override {
        if (tls_) {
            esp_tls_conn_destroy(tls_);
            tls_ = nullptr;
        }
        if (sock_ >= 0) {
            lwip_close(sock_);
            sock_ = -1;
        }
        resolving_ = false;
        if (state_ != State::Error) state_ = State::Idle;
    }

    State state() const override { return state_; }
    const char *lastError() const override { return err_; }

private:
    bool startConnectWithIp(uint32_t ipAddr) {
        if (useTls_) {
            struct in_addr in{};
            in.s_addr = ipAddr;
            inet_ntoa_r(in, resolvedIpStr_, sizeof(resolvedIpStr_));

            esp_tls_cfg_t cfg = makeTlsConfig(tlsVerify_, host_);
            tls_ = esp_tls_init();
            if (!tls_) {
                err_ = "esp_tls_init failed";
                state_ = State::Error;
                return false;
            }
            const int rc = esp_tls_conn_new_async(resolvedIpStr_,
                                                  static_cast<int>(std::strlen(resolvedIpStr_)),
                                                  port_, &cfg, tls_);
            if (rc == 1) state_ = State::Open;
            else if (rc == 0) state_ = State::Handshaking;
            else {
                dnsInvalidate(host_);
                err_ = "esp_tls connect failed";
                close();
                state_ = State::Error;
                return false;
            }
            return true;
        }
        return startNonblockSocketConnect(ipAddr);
    }

    bool startNonblockSocketConnect(uint32_t ipAddr) {
        sock_ = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
        if (sock_ < 0) {
            err_ = "socket create failed";
            state_ = State::Error;
            return false;
        }
        const int flags = lwip_fcntl(sock_, F_GETFL, 0);
        lwip_fcntl(sock_, F_SETFL, flags | O_NONBLOCK);
        const int one = 1;
        lwip_setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        struct sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_port = htons(port_);
        sin.sin_addr.s_addr = ipAddr;

        const int rc = lwip_connect(sock_, reinterpret_cast<const struct sockaddr *>(&sin), sizeof(sin));
        if (rc == 0) {
            state_ = State::Open;
            return true;
        }
        if (errno == EINPROGRESS) {
            state_ = State::Connecting;
            return true;
        }
        dnsInvalidate(host_);
        lwip_close(sock_);
        sock_ = -1;
        err_ = "socket connect failed";
        state_ = State::Error;
        return false;
    }

    static esp_tls_cfg_t makeTlsConfig(bool tlsVerify, const char *sniHost) {
        esp_tls_cfg_t cfg{};
        cfg.non_block = true;
        cfg.timeout_ms = 2000;
        cfg.common_name = sniHost[0] == '\0' ? nullptr : sniHost;
        cfg.skip_common_name = !tlsVerify;
#if __has_include("esp_crt_bundle.h")
        if (tlsVerify) {
            cfg.crt_bundle_attach = esp_crt_bundle_attach;
        }
#endif
        return cfg;
    }

    esp_tls_t *tls_ = nullptr;
    int sock_ = -1;
    char host_[kHostMax] = {};
    char resolvedIpStr_[24] = {};
    uint16_t port_ = 80;
    bool useTls_ = false;
    bool tlsVerify_ = true;
    bool resolving_ = false;
    uint64_t connectDeadlineMs_ = 0;
    State state_ = State::Idle;
    const char *err_ = "";  // a literal, or errBuf_
    char errBuf_[32] = {};
};

}  // namespace

std::unique_ptr<ITcpTlsStream> Esp32Platform::createStream() {
    return std::make_unique<EspTcpTlsStream>();
}

uint64_t Esp32Platform::nowMs() const {
    return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

std::time_t Esp32Platform::nowWallSec() const {
    return std::time(nullptr);
}

void Esp32Platform::fillRandom(uint8_t *buf, size_t len) {
    esp_fill_random(buf, len);
}

std::string Esp32Platform::resolveEnv(const std::string &name) const {
    const auto it = env_.find(name);
    return it != env_.end() ? it->second : std::string();
}

std::string Esp32Platform::readFileText(const std::string &path) const {
    auto it = files_.find(path);
    if (it != files_.end()) return it->second;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return {};
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

static void *espAllocPixelBuf(size_t bytes) {
    if (bytes == 0) return nullptr;
    // Keep scanline/strip buffers (<= 24 KB) in fast 1-cycle internal SRAM regardless of
    // CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL, while large full-frame buffers use PSRAM.
    if (bytes <= 24576u) {
        if (void *p = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)) {
            return p;
        }
    }
    return heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
}

static void espFreePixelBuf(void *p) {
    if (p) heap_caps_free(p);
}

PixelAllocator Esp32Platform::pixelAllocator() const {
    return {espAllocPixelBuf, espFreePixelBuf};
}

bool Esp32Platform::preferScrapeGzip() const {
    // gzip shrinks ~50-60 KB Prometheus scrapes to ~7 KB, but the ESP inflater buffers each
    // compressed body and keeps a 32 KB window + 9 KB of tables. Without PSRAM (plain ESP32) that
    // SRAM is worth more than the bandwidth: plain-text bodies stream through the parser unbuffered.
#ifdef CONFIG_SPIRAM
    return true;
#else
    return false;
#endif
}

size_t Esp32Platform::gzipBufferReserve() const {
#ifdef CONFIG_SPIRAM
    // Reserve >16 KB so ESP32-S3 allocates gzRawBuf_ in PSRAM rather than internal SRAM.
    return 20480u;
#else
    return 0u;
#endif
}

void Esp32Platform::prepareLoopTask() {
    ensureDnsResolver();

    // newlib: the locks behind gettimeofday()/time() and the TZ rules, made on first use.
    struct timeval tv {};
    gettimeofday(&tv, nullptr);
    const std::time_t t = std::time(nullptr);
    std::tm tm {};
    localtime_r(&t, &tm);
    // newlib's strtod and printf("%f") work in big numbers it keeps per task, by size, once
    // made: make them now for the sizes a dashboard's numbers need, exporter values from 1e-9 (ns
    // timings) to 2^64 (counters) and a margin. (Extreme doubles would pin buckets never used.)
    static const char *const kNumbers[] = {"0.1", "3.3e-5", "1e-9", "0.000123456789012345", "123456789.123456789",
                                           "9007199254740993", "1.8446744073709551615e19", "6.02214076e23",
                                           "9.87654321098765432e29", "1.2345678901234567e-05",
                                           "9.8765432109876543e+15"};
    char buf[64];  // room for "%.6f" of the largest of them
    for (const char *n : kNumbers) {
        const double v = std::strtod(n, nullptr);
        std::snprintf(buf, sizeof(buf), "%.17g", v);
        std::snprintf(buf, sizeof(buf), "%.6f", v);
        std::snprintf(buf, sizeof(buf), "%.1f", v);
        std::snprintf(buf, sizeof(buf), "%.0f", v);
        std::snprintf(buf, sizeof(buf), "%e", v);
        asm volatile("" : : "r"(buf) : "memory");  // the formatting is the point: keep it
    }

    // lwIP: the per-thread semaphore its socket calls use, made on this task's first one.
    const int sock = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock >= 0) lwip_close(sock);
}

}  // namespace yad
#endif
