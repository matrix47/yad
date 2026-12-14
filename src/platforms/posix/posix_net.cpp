#include "yad/posix_platform.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

namespace yad {

namespace {

// ---- Shared, non-blocking name resolver -------------------------------------------------
// getaddrinfo() can block for many seconds (e.g. a VPN-only DNS server that is unreachable),
// and streams are driven from the caller's event loop (plasmashell's GUI thread in the Plasma
// applet). Lookups run on a background thread, at most one per host:port at a time, and
// results are cached briefly so that retries don't queue more lookups (same idea as the
// yad_dns worker in esp32_platform.cpp).

constexpr uint64_t kDnsOkTtlMs = 60000;
constexpr uint64_t kDnsFailTtlMs = 3000;

struct ResolvedAddr {
    int family = 0;
    int socktype = 0;
    int protocol = 0;
    sockaddr_storage addr{};
    socklen_t len = 0;
};

std::vector<ResolvedAddr> toAddrs(const struct addrinfo *res) {
    std::vector<ResolvedAddr> out;
    for (const struct addrinfo *rp = res; rp != nullptr; rp = rp->ai_next) {
        if (!rp->ai_addr || rp->ai_addrlen > sizeof(sockaddr_storage)) continue;
        ResolvedAddr a;
        a.family = rp->ai_family;
        a.socktype = rp->ai_socktype;
        a.protocol = rp->ai_protocol;
        std::memcpy(&a.addr, rp->ai_addr, rp->ai_addrlen);
        a.len = rp->ai_addrlen;
        out.push_back(a);
    }
    return out;
}

uint64_t monoMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

class DnsCache {
public:
    enum class Result { Pending, Ok, Failed };

    static DnsCache &instance() {
        // Never destroyed: a detached lookup thread may still finish while the process exits.
        static DnsCache *cache = new DnsCache();
        return *cache;
    }

    // Returns Ok with the addresses, Failed with an error, or Pending while a lookup runs
    // (starting one if none is running and the cached result is missing or stale).
    Result lookup(const std::string &host, const std::string &port, std::vector<ResolvedAddr> &addrs,
                  std::string &err) {
        const std::string key = host + '\n' + port;
        std::lock_guard<std::mutex> lock(mu_);
        Entry &e = entries_[key];
        if (e.inflight) return Result::Pending;
        if (e.expireMs > monoMs()) {
            if (e.addrs.empty()) {
                err = e.err;
                return Result::Failed;
            }
            addrs = e.addrs;
            return Result::Ok;
        }
        try {
            std::thread(&DnsCache::resolve, this, key, host, port).detach();
        } catch (const std::system_error &ex) {
            err = ex.what();
            return Result::Failed;
        }
        e.inflight = true;
        return Result::Pending;
    }

private:
    struct Entry {
        bool inflight = false;
        uint64_t expireMs = 0;
        std::vector<ResolvedAddr> addrs;  // empty: the lookup failed
        std::string err;
    };

    void resolve(std::string key, std::string host, std::string port) {
        struct addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo *res = nullptr;
        const int gai = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
        std::vector<ResolvedAddr> addrs;
        if (gai == 0 && res) addrs = toAddrs(res);
        if (res) ::freeaddrinfo(res);

        std::lock_guard<std::mutex> lock(mu_);
        Entry &e = entries_[key];
        e.inflight = false;
        e.addrs = std::move(addrs);
        e.err = gai ? ::gai_strerror(gai) : (e.addrs.empty() ? "DNS lookup failed" : "");
        e.expireMs = monoMs() + (e.addrs.empty() ? kDnsFailTtlMs : kDnsOkTtlMs);
    }

    std::mutex mu_;
    std::unordered_map<std::string, Entry> entries_;
};

class PosixTcpTlsStream : public ITcpTlsStream {
public:
    PosixTcpTlsStream() = default;
    ~PosixTcpTlsStream() override { close(); }

    bool beginConnect(const std::string &host, uint16_t port, bool useTls, bool tlsVerify) override {
        close();
        err_.clear();
        host_ = host;
        useTls_ = useTls;
        tlsVerify_ = tlsVerify;

        char portStr[16];
        std::snprintf(portStr, sizeof(portStr), "%u", static_cast<unsigned>(port));
        port_ = portStr;

        // Numeric addresses resolve without touching the network: do them inline.
        struct addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_NUMERICHOST;
        struct addrinfo *res = nullptr;
        if (::getaddrinfo(host.c_str(), portStr, &hints, &res) == 0 && res) {
            const auto addrs = toAddrs(res);
            ::freeaddrinfo(res);
            return connectAny(addrs);
        }

        resolving_ = true;
        state_ = State::Connecting;
        resolveStep();  // a cached answer connects right away
        return state_ != State::Error;
    }

    State pollConnect() override {
        if (state_ == State::Open || state_ == State::Error || state_ == State::Idle) {
            return state_;
        }

        if (resolving_) {
            resolveStep();
            if (resolving_ || state_ == State::Error) return state_;
            if (state_ != State::Connecting) return pollConnect();
        }

        if (state_ == State::Connecting) {
            struct pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLOUT;
            const int pr = ::poll(&pfd, 1, 0);
            if (pr < 0) {
                err_ = std::strerror(errno);
                close();
                state_ = State::Error;
                return state_;
            }
            if (pr == 0) return state_;

            int soErr = 0;
            socklen_t len = sizeof(soErr);
            if (::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0 || soErr != 0) {
                err_ = std::strerror(soErr ? soErr : errno);
                close();
                state_ = State::Error;
                return state_;
            }

            if (!useTls_) {
                state_ = State::Open;
                return state_;
            }
            if (!initTls()) {
                close();
                state_ = State::Error;
                return state_;
            }
            state_ = State::Handshaking;
        }

        if (state_ == State::Handshaking) {
            const int rc = ::mbedtls_ssl_handshake(&ssl_);
            if (rc == 0) {
                state_ = State::Open;
            } else if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
                char buf[128];
                ::mbedtls_strerror(rc, buf, sizeof(buf));
                err_ = buf;
                close();
                state_ = State::Error;
            }
        }
        return state_;
    }

    int read(uint8_t *buf, size_t maxLen) override {
        if (state_ != State::Open || fd_ < 0) return -1;
        if (!useTls_) {
            const ssize_t n = ::recv(fd_, buf, maxLen, MSG_DONTWAIT);
            if (n > 0) return static_cast<int>(n);
            if (n == 0) {
                err_ = "EOF";
                return -1;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            err_ = std::strerror(errno);
            return -1;
        }

        const int rc = ::mbedtls_ssl_read(&ssl_, buf, maxLen);
        if (rc > 0) return rc;
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
        if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || rc == 0) {
            err_ = "EOF";
            return -1;
        }
        char ebuf[128];
        ::mbedtls_strerror(rc, ebuf, sizeof(ebuf));
        err_ = ebuf;
        return -1;
    }

    int write(const uint8_t *buf, size_t len) override {
        if (state_ != State::Open || fd_ < 0) return -1;
        if (len == 0) return 0;
        if (!useTls_) {
            const ssize_t n = ::send(fd_, buf, len, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n >= 0) return static_cast<int>(n);
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            err_ = std::strerror(errno);
            return -1;
        }

        const int rc = ::mbedtls_ssl_write(&ssl_, buf, len);
        if (rc >= 0) return rc;
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
        char ebuf[128];
        ::mbedtls_strerror(rc, ebuf, sizeof(ebuf));
        err_ = ebuf;
        return -1;
    }

    void close() override {
        resolving_ = false;  // a lookup still running finishes on its own and fills the cache
        if (tlsInit_) {
            ::mbedtls_ssl_free(&ssl_);
            ::mbedtls_ssl_config_free(&conf_);
            ::mbedtls_ctr_drbg_free(&ctrDrbg_);
            ::mbedtls_entropy_free(&entropy_);
            ::mbedtls_x509_crt_free(&caCert_);
            tlsInit_ = false;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        if (state_ != State::Error) {
            state_ = State::Idle;
        }
    }

    State state() const override { return state_; }
    std::string lastError() const override { return err_; }

private:
    // Checks the shared resolver; on an answer, starts connecting.
    void resolveStep() {
        std::vector<ResolvedAddr> addrs;
        std::string err;
        switch (DnsCache::instance().lookup(host_, port_, addrs, err)) {
        case DnsCache::Result::Pending:
            return;
        case DnsCache::Result::Failed:
            resolving_ = false;
            err_ = err.empty() ? "DNS lookup failed" : err;
            state_ = State::Error;
            return;
        case DnsCache::Result::Ok:
            resolving_ = false;
            connectAny(addrs);
            return;
        }
    }

    // Starts a non-blocking connect to the first address that accepts one.
    bool connectAny(const std::vector<ResolvedAddr> &addrs) {
        int lastErrno = 0;
        for (const ResolvedAddr &a : addrs) {
            const int sock = ::socket(a.family, a.socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, a.protocol);
            if (sock < 0) {
                lastErrno = errno;
                continue;
            }
            const int rc = ::connect(sock, reinterpret_cast<const sockaddr *>(&a.addr), a.len);
            if (rc == 0 || errno == EINPROGRESS) {
                fd_ = sock;
                state_ = (rc == 0) ? (useTls_ ? State::Handshaking : State::Open) : State::Connecting;
                break;
            }
            lastErrno = errno;
            ::close(sock);
        }
        if (fd_ < 0) {
            err_ = std::strerror(lastErrno ? lastErrno : ECONNREFUSED);
            state_ = State::Error;
            return false;
        }
        if (state_ == State::Handshaking && !initTls()) {
            close();
            state_ = State::Error;
            return false;
        }
        return true;
    }

    static int bioSend(void *ctx, const unsigned char *buf, size_t len) {
        auto *self = static_cast<PosixTcpTlsStream *>(ctx);
        const ssize_t n = ::send(self->fd_, buf, len, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n >= 0) return static_cast<int>(n);
        if (errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_WRITE;
        return -1;
    }

    static int bioRecv(void *ctx, unsigned char *buf, size_t len) {
        auto *self = static_cast<PosixTcpTlsStream *>(ctx);
        const ssize_t n = ::recv(self->fd_, buf, len, MSG_DONTWAIT);
        if (n > 0) return static_cast<int>(n);
        if (n == 0) return MBEDTLS_ERR_SSL_CONN_EOF;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_READ;
        return -1;
    }

    bool initTls() {
        ::mbedtls_ssl_init(&ssl_);
        ::mbedtls_ssl_config_init(&conf_);
        ::mbedtls_ctr_drbg_init(&ctrDrbg_);
        ::mbedtls_entropy_init(&entropy_);
        ::mbedtls_x509_crt_init(&caCert_);
        tlsInit_ = true;

        const char *pers = "yad_tls";
        if (::mbedtls_ctr_drbg_seed(&ctrDrbg_, ::mbedtls_entropy_func, &entropy_,
                                    reinterpret_cast<const unsigned char *>(pers), std::strlen(pers)) != 0) {
            err_ = "ctr_drbg_seed failed";
            return false;
        }

        if (::mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT,
                                          MBEDTLS_SSL_TRANSPORT_STREAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
            err_ = "ssl_config_defaults failed";
            return false;
        }

        ::mbedtls_ssl_conf_rng(&conf_, ::mbedtls_ctr_drbg_random, &ctrDrbg_);
        if (tlsVerify_) {
            if (::mbedtls_x509_crt_parse_file(&caCert_, "/etc/ssl/certs/ca-certificates.crt") == 0) {
                ::mbedtls_ssl_conf_ca_chain(&conf_, &caCert_, nullptr);
            }
            ::mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_REQUIRED);
        } else {
            ::mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_NONE);
        }

        if (::mbedtls_ssl_setup(&ssl_, &conf_) != 0) {
            err_ = "ssl_setup failed";
            return false;
        }
        ::mbedtls_ssl_set_hostname(&ssl_, host_.c_str());
        ::mbedtls_ssl_set_bio(&ssl_, this, bioSend, bioRecv, nullptr);
        return true;
    }

    int fd_ = -1;
    bool useTls_ = false;
    bool tlsVerify_ = true;
    bool tlsInit_ = false;
    std::string host_;
    std::string err_;
    State state_ = State::Idle;
    std::string port_;
    bool resolving_ = false;

    mbedtls_ssl_context ssl_{};
    mbedtls_ssl_config conf_{};
    mbedtls_ctr_drbg_context ctrDrbg_{};
    mbedtls_entropy_context entropy_{};
    mbedtls_x509_crt caCert_{};
};

}  // namespace

std::unique_ptr<ITcpTlsStream> PosixPlatform::createStream() {
    return std::make_unique<PosixTcpTlsStream>();
}

}  // namespace yad
