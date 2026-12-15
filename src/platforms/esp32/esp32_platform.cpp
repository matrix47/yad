#include "esp32_platform.hpp"

#ifdef ESP_PLATFORM
#include "esp_jpeg_dec.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <esp_heap_caps.h>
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
#include <unordered_map>

namespace yad {

namespace {

static uint64_t monoMs() {
    return static_cast<uint64_t>(esp_timer_get_time() / 1000ULL);
}

struct DnsCacheEntry {
    uint32_t ipAddr = 0;  // IPv4 s_addr (network byte order)
    uint64_t expireMs = 0;
    bool ok = false;
    bool inflight = false;
};

struct DnsReq {
    char host[96];
};

static portMUX_TYPE s_dnsInitMux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_dnsMutex = nullptr;
static QueueHandle_t s_dnsQueue = nullptr;
static std::unordered_map<std::string, DnsCacheEntry> *s_dnsCache = nullptr;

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
        auto &entry = (*s_dnsCache)[req.host];
        entry.ipAddr = resolvedIp;
        entry.ok = ok;
        entry.expireMs = now + (ok ? 300000ULL : 3000ULL);
        entry.inflight = false;
        xSemaphoreGive(s_dnsMutex);
    }
}

static void ensureDnsResolver() {
    portENTER_CRITICAL(&s_dnsInitMux);
    const bool already = (s_dnsMutex != nullptr);
    portEXIT_CRITICAL(&s_dnsInitMux);
    if (already) return;

    SemaphoreHandle_t mtx = xSemaphoreCreateMutex();
    QueueHandle_t q = xQueueCreate(16, sizeof(DnsReq));
    auto *cache = new std::unordered_map<std::string, DnsCacheEntry>();

    bool startWorker = false;
    portENTER_CRITICAL(&s_dnsInitMux);
    if (s_dnsMutex == nullptr) {
        s_dnsMutex = mtx;
        s_dnsQueue = q;
        s_dnsCache = cache;
        startWorker = true;
    }
    portEXIT_CRITICAL(&s_dnsInitMux);

    if (startWorker) {
        xTaskCreate(dnsWorkerTask, "yad_dns", 4096, nullptr, 3, nullptr);
    } else {
        vSemaphoreDelete(mtx);
        vQueueDelete(q);
        delete cache;
    }
}

// Non-blocking lookup: sets done=true if resolved or negative-cached; done=false if queued async.
static void dnsLookupAsync(const std::string &host, bool enqueueIfNeeded, uint32_t &outIp, bool &outDone) {
    outIp = 0;
    outDone = false;

    struct in_addr lit{};
    if (inet_aton(host.c_str(), &lit) != 0) {
        outIp = lit.s_addr;
        outDone = true;
        return;
    }
    if (host.empty() || host.size() >= sizeof(DnsReq::host)) {
        outDone = true;
        return;
    }

    ensureDnsResolver();
    const uint64_t now = monoMs();

    xSemaphoreTake(s_dnsMutex, portMAX_DELAY);
    auto &entry = (*s_dnsCache)[host];
    if (!entry.inflight && now < entry.expireMs) {
        outIp = entry.ok ? entry.ipAddr : 0;
        outDone = true;
        xSemaphoreGive(s_dnsMutex);
        return;
    }
    if (!entry.inflight && enqueueIfNeeded) {
        DnsReq req{};
        std::strncpy(req.host, host.c_str(), sizeof(req.host) - 1);
        if (xQueueSend(s_dnsQueue, &req, 0) == pdTRUE) {
            entry.inflight = true;
        } else {
            // Queue full; fail fast without blocking UI
            outDone = true;
        }
    }
    xSemaphoreGive(s_dnsMutex);
}

static void dnsInvalidate(const std::string &host) {
    if (!s_dnsMutex) return;
    xSemaphoreTake(s_dnsMutex, portMAX_DELAY);
    auto it = s_dnsCache->find(host);
    if (it != s_dnsCache->end() && !it->second.inflight) {
        it->second.expireMs = 0;
    }
    xSemaphoreGive(s_dnsMutex);
}

class EspTcpTlsStream : public ITcpTlsStream {
public:
    ~EspTcpTlsStream() override { close(); }

    bool beginConnect(const std::string &host, uint16_t port, bool useTls, bool tlsVerify) override {
        close();
        host_ = host;
        resolvedIpStr_.clear();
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
            const char *target = resolvedIpStr_.empty() ? host_.c_str() : resolvedIpStr_.c_str();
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
                err_ = "TCP SO_ERROR=" + std::to_string(soErr);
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
    std::string lastError() const override { return err_; }

private:
    bool startConnectWithIp(uint32_t ipAddr) {
        if (useTls_) {
            struct in_addr in{};
            in.s_addr = ipAddr;
            char ipBuf[24] = {};
            inet_ntoa_r(in, ipBuf, sizeof(ipBuf));
            resolvedIpStr_ = ipBuf;

            esp_tls_cfg_t cfg = makeTlsConfig(tlsVerify_, host_);
            tls_ = esp_tls_init();
            if (!tls_) {
                err_ = "esp_tls_init failed";
                state_ = State::Error;
                return false;
            }
            const int rc = esp_tls_conn_new_async(resolvedIpStr_.c_str(),
                                                  static_cast<int>(resolvedIpStr_.size()),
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

    static esp_tls_cfg_t makeTlsConfig(bool tlsVerify, const std::string &sniHost) {
        esp_tls_cfg_t cfg{};
        cfg.non_block = true;
        cfg.timeout_ms = 2000;
        cfg.common_name = sniHost.empty() ? nullptr : sniHost.c_str();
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
    std::string host_;
    std::string resolvedIpStr_;
    uint16_t port_ = 80;
    bool useTls_ = false;
    bool tlsVerify_ = true;
    bool resolving_ = false;
    uint64_t connectDeadlineMs_ = 0;
    State state_ = State::Idle;
    std::string err_;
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
    if (name == "HA_TOKEN" && !haToken_.empty()) return haToken_;
    if (name == "IMMICH_API_KEY" && !immichApiKey_.empty()) return immichApiKey_;
    return {};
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

static bool espDecodeOnce(uint8_t *data, size_t len, int outW, int outH, Image565 &out, std::string &err) {
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    jpeg_dec_handle_t dec = nullptr;
    jpeg_dec_io_t io = {};
    io.inbuf = data;
    io.inbuf_len = static_cast<int>(len);
    jpeg_dec_header_info_t info = {};

    // Header first, to know whether scaling is needed at all.
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) {
        err = "jpeg_dec_open";
        return false;
    }
    jpeg_error_t rc = jpeg_dec_parse_header(dec, &io, &info);
    jpeg_dec_close(dec);
    dec = nullptr;
    if (rc != JPEG_ERR_OK) {
        err = "header rc=" + std::to_string(static_cast<int>(rc));
        return false;
    }
    // The decoder scales down by at most 1/8 (to multiples of 8). Wider panoramas than that
    // decode at the smallest size it allows, as RGB888, and are resampled to outW x outH here.
    const auto minScaled = [](int src) { return ((src + 7) / 8 + 7) / 8 * 8; };
    const int midW = std::max(outW, minScaled(info.width));
    const int midH = std::max(outH, minScaled(info.height));
    const bool twoStep = midW != outW || midH != outH;
    if (info.width != midW || info.height != midH) {
        cfg.scale.width = static_cast<uint16_t>(midW);
        cfg.scale.height = static_cast<uint16_t>(midH);
    }
    if (twoStep) cfg.output_type = JPEG_PIXEL_FORMAT_RGB888;

    io = {};
    io.inbuf = data;
    io.inbuf_len = static_cast<int>(len);
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) {
        err = "jpeg_dec_open(scale)";
        return false;
    }
    bool ok = false;
    int outLen = 0;
    rc = jpeg_dec_parse_header(dec, &io, &info);
    if (rc == JPEG_ERR_OK) rc = jpeg_dec_get_outbuf_len(dec, &outLen);
    if (rc == JPEG_ERR_OK && twoStep && outLen == midW * midH * 3) {
        // Check each block before allocating it, since a failed allocation aborts.
        const size_t outBytes = static_cast<size_t>(outW) * outH * sizeof(uint16_t);
        if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < static_cast<size_t>(outLen) + 64 * 1024) {
            err = "no memory for decoded image";
        } else {
            std::vector<uint8_t, Aligned16Allocator<uint8_t>> rgb(static_cast<size_t>(outLen));
            io.outbuf = rgb.data();
            rc = jpeg_dec_process(dec, &io);
            jpeg_dec_close(dec);
            dec = nullptr;
            if (rc == JPEG_ERR_OK) {
                if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < outBytes + 64 * 1024) {
                    err = "no memory for resampled image";
                } else {
                    resampleRgb888To565(rgb.data(), midW, midH, midW * 3, out, outW, outH);
                    ok = true;
                }
            }
        }
    } else if (rc == JPEG_ERR_OK && !twoStep && outLen == outW * outH * 2) {
        // Decode straight into the (16-byte-aligned) image instead of a decoder buffer plus a copy:
        // the copy needed a second ~700 KB block, which fragmented PSRAM often could not supply.
        // Check first, since a failed allocation aborts.
        if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < static_cast<size_t>(outLen) + 64 * 1024) {
            err = "no memory for decoded image";
        } else {
            out.px.resize(static_cast<size_t>(outW) * outH);
            io.outbuf = reinterpret_cast<uint8_t *>(out.px.data());
            rc = jpeg_dec_process(dec, &io);
            if (rc == JPEG_ERR_OK) {
                out.width = outW;
                out.height = outH;
                ok = true;
            } else {
                out.clear();
            }
        }
    } else if (rc == JPEG_ERR_OK) {
        err = "unexpected out size " + std::to_string(outLen);
    }
    if (!ok && err.empty()) err = "rc=" + std::to_string(static_cast<int>(rc));
    if (dec) jpeg_dec_close(dec);
    return ok;
}

size_t Esp32Platform::largestFreeBlock() const {
    return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
}

bool Esp32Platform::decodeJpeg(uint8_t *data, size_t len, size_t capacity, int outW, int outH, Image565 &out,
                               std::string &err) {
    // esp_new_jpeg is strictly baseline (SOF0, 2 DC + 2 AC Huffman tables). Encoders such as Immich's
    // emit SOF1 with a third table, so re-encode those losslessly to standard tables first.
    if (jpegIsStrictBaseline(data, len)) return espDecodeOnce(data, len, outW, outH, out, err);

    // Preferred: transcode inside the download buffer, so no second multi-MB block is needed
    // (separate buffers fragmented PSRAM until large previews no longer fit).
    std::string terr;
    if (capacity >= len + 64 * 1024) {
        size_t outLen = 0;
        if (!jpegToBaselineInPlace(data, len, capacity, outLen, &terr)) {
            err = "transcode: " + terr;
            return false;
        }
        return espDecodeOnce(data, outLen, outW, outH, out, err);
    }

    // Fallback: a temporary buffer, only if the heap has a block for it (a failed operator new
    // aborts). Retry once larger, since re-encoding can grow small, highly compressed files a lot.
    const size_t reserves[] = {jpegInPlaceCapacity(len), len * 2 + 64 * 1024};
    for (size_t reserve : reserves) {
        const size_t need = reserve + 64 * 1024;
        const size_t largest = largestFreeBlock();
        if (largest < need) {
            err = "no memory to transcode (need " + std::to_string(need / 1024) + " KB, largest " +
                  std::to_string(largest / 1024) + " KB)";
            return false;
        }
        std::vector<uint8_t> baseline;
        if (jpegToBaseline(data, len, baseline, &terr, reserve)) {
            return espDecodeOnce(baseline.data(), baseline.size(), outW, outH, out, err);
        }
        if (terr != "transcoded output too large") break;
    }
    err = "transcode: " + terr;
    return false;
}

}  // namespace yad
#endif
