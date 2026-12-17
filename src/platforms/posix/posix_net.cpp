#include "yad/posix_platform.hpp"
#include "yad/net_proto.hpp"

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
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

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
// applet). Lookups run on a background thread, at most one per host at a time, and
// results are cached briefly so that retries don't queue more lookups (same idea as the
// yad_dns worker in esp32_platform.cpp).

constexpr uint64_t kDnsOkTtlMs = 60000;
constexpr uint64_t kDnsFailTtlMs = 3000;
constexpr size_t kHostMax = 256;
constexpr int kMaxAddrs = 8;
constexpr size_t kDnsEntries = 32;
constexpr int kDnsWorkers = 4;  // lookups that may hang at once without holding up the others

struct ResolvedAddr {
    int family = 0;
    int socktype = 0;
    int protocol = 0;
    sockaddr_storage addr{};
    socklen_t len = 0;
};

struct AddrList {
    ResolvedAddr a[kMaxAddrs];
    int n = 0;
};

void toAddrs(const struct addrinfo *res, AddrList &out) {
    out.n = 0;
    for (const struct addrinfo *rp = res; rp != nullptr && out.n < kMaxAddrs; rp = rp->ai_next) {
        if (!rp->ai_addr || rp->ai_addrlen > sizeof(sockaddr_storage)) continue;
        ResolvedAddr &a = out.a[out.n++];
        a.family = rp->ai_family;
        a.socktype = rp->ai_socktype;
        a.protocol = rp->ai_protocol;
        std::memcpy(&a.addr, rp->ai_addr, rp->ai_addrlen);
        a.len = rp->ai_addrlen;
    }
}

void setPort(ResolvedAddr &a, uint16_t port) {
    if (a.family == AF_INET) reinterpret_cast<sockaddr_in *>(&a.addr)->sin_port = htons(port);
    else if (a.family == AF_INET6) reinterpret_cast<sockaddr_in6 *>(&a.addr)->sin6_port = htons(port);
}

// A numeric IPv4 or IPv6 address, without getaddrinfo (which allocates).
bool parseNumericHost(const char *host, uint16_t port, AddrList &out) {
    out.n = 0;
    ResolvedAddr &a = out.a[0];
    a = ResolvedAddr{};
    a.socktype = SOCK_STREAM;
    a.protocol = IPPROTO_TCP;
    auto *v4 = reinterpret_cast<sockaddr_in *>(&a.addr);
    auto *v6 = reinterpret_cast<sockaddr_in6 *>(&a.addr);
    if (::inet_pton(AF_INET, host, &v4->sin_addr) == 1) {
        a.family = v4->sin_family = AF_INET;
        v4->sin_port = htons(port);
        a.len = sizeof(sockaddr_in);
    } else if (::inet_pton(AF_INET6, host, &v6->sin6_addr) == 1) {
        a.family = v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(port);
        a.len = sizeof(sockaddr_in6);
    } else {
        return false;
    }
    out.n = 1;
    return true;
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
        // Never destroyed: a lookup thread may still be in getaddrinfo while the process exits.
        static DnsCache *cache = new DnsCache();
        return *cache;
    }

    // Returns Ok with the addresses, Failed with an error, or Pending while a lookup runs
    // (asking for one if none is running and the cached result is missing or stale).
    // The addresses come without a port (the caller sets it): one entry serves every port.
    Result lookup(const char *host, AddrList &addrs, const char *&err) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!workersStarted_) {
            workersStarted_ = true;
            for (int i = 0; i < kDnsWorkers; ++i) {
                try {
                    std::thread(&DnsCache::workerLoop, this).detach();
                } catch (const std::system_error &) {
                    break;
                }
            }
        }
        Entry *e = entry(host, true);
        if (!e) return Result::Pending;  // every entry is being looked up
        const uint64_t now = monoMs();
        e->usedMs = now;
        if (e->inflight) return Result::Pending;
        if (e->expireMs > now) {
            if (e->addrs.n == 0) {
                err = e->err;
                return Result::Failed;
            }
            addrs = e->addrs;
            return Result::Ok;
        }
        e->inflight = true;
        e->claimed = false;
        cv_.notify_one();
        return Result::Pending;
    }

private:
    struct Entry {
        char host[kHostMax] = {};  // "" = free
        bool inflight = false;
        bool claimed = false;  // a worker is resolving it
        uint64_t expireMs = 0;
        uint64_t usedMs = 0;
        AddrList addrs;  // none: the lookup failed
        const char *err = "";
    };

    // The host's entry; with create, a free or the least recently used idle one is taken. An empty
    // name would look like a free entry, so there is none for it.
    Entry *entry(const char *host, bool create) { return hostTableEntry(entries_, host, create); }

    void workerLoop() {
        char host[kHostMax];
        std::unique_lock<std::mutex> lock(mu_);
        while (true) {
            Entry *job = nullptr;
            cv_.wait(lock, [&] {
                for (Entry &e : entries_) {
                    if (e.inflight && !e.claimed) {
                        job = &e;
                        return true;
                    }
                }
                return false;
            });
            job->claimed = true;
            std::strcpy(host, job->host);
            lock.unlock();

            struct addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            struct addrinfo *res = nullptr;
            const int gai = ::getaddrinfo(host, nullptr, &hints, &res);
            AddrList addrs;
            if (gai == 0 && res) toAddrs(res, addrs);
            if (res) ::freeaddrinfo(res);

            // The job stays put meanwhile: an entry being looked up is never reused.
            lock.lock();
            job->inflight = false;
            job->claimed = false;
            job->addrs = addrs;
            job->err = gai ? ::gai_strerror(gai) : (addrs.n == 0 ? "DNS lookup failed" : "");
            job->expireMs = monoMs() + (addrs.n == 0 ? kDnsFailTtlMs : kDnsOkTtlMs);
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    bool workersStarted_ = false;
    Entry entries_[kDnsEntries];
};

class PosixTcpTlsStream : public ITcpTlsStream {
public:
    PosixTcpTlsStream() = default;
    ~PosixTcpTlsStream() override { close(); }

    bool beginConnect(std::string_view host, uint16_t port, bool useTls, bool tlsVerify) override {
        close();
        err_ = "";
        if (host.empty() || host.size() >= sizeof(host_)) {
            err_ = host.empty() ? "no host name" : "host name too long";
            state_ = State::Error;
            return false;
        }
        host.copy(host_, host.size());
        host_[host.size()] = '\0';
        useTls_ = useTls;
        tlsVerify_ = tlsVerify;
        port_ = port;

        // Numeric addresses resolve without touching the network: do them inline.
        if (parseNumericHost(host_, port, addrs_)) return connectAny(addrs_);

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
                setErrno(errno);
                close();
                state_ = State::Error;
                return state_;
            }
            if (pr == 0) return state_;

            int soErr = 0;
            socklen_t len = sizeof(soErr);
            if (::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0 || soErr != 0) {
                setErrno(soErr ? soErr : errno);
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
                ::mbedtls_strerror(rc, errBuf_, sizeof(errBuf_));
                err_ = errBuf_;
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
            setErrno(errno);
            return -1;
        }

        const int rc = ::mbedtls_ssl_read(&ssl_, buf, maxLen);
        if (rc > 0) return rc;
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
        if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || rc == 0) {
            err_ = "EOF";
            return -1;
        }
        ::mbedtls_strerror(rc, errBuf_, sizeof(errBuf_));
        err_ = errBuf_;
        return -1;
    }

    int write(const uint8_t *buf, size_t len) override {
        if (state_ != State::Open || fd_ < 0) return -1;
        if (len == 0) return 0;
        if (!useTls_) {
            const ssize_t n = ::send(fd_, buf, len, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n >= 0) return static_cast<int>(n);
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            setErrno(errno);
            return -1;
        }

        const int rc = ::mbedtls_ssl_write(&ssl_, buf, len);
        if (rc >= 0) return rc;
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
        ::mbedtls_strerror(rc, errBuf_, sizeof(errBuf_));
        err_ = errBuf_;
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
    const char *lastError() const override { return err_; }

private:
    // errno's text, in this stream's own buffer (strerror's is shared between threads).
    void setErrno(int e) { err_ = errnoText(::strerror_r(e, errBuf_, sizeof(errBuf_)), errBuf_); }
    static const char *errnoText(int rc, const char *buf) { return rc == 0 ? buf : "I/O error"; }  // XSI
    static const char *errnoText(const char *text, const char *) { return text; }                 // GNU

    // Checks the shared resolver; on an answer, starts connecting.
    void resolveStep() {
        const char *err = "";
        switch (DnsCache::instance().lookup(host_, addrs_, err)) {
        case DnsCache::Result::Pending:
            return;
        case DnsCache::Result::Failed:
            resolving_ = false;
            err_ = err[0] ? err : "DNS lookup failed";
            state_ = State::Error;
            return;
        case DnsCache::Result::Ok:
            resolving_ = false;
            for (int i = 0; i < addrs_.n; ++i) setPort(addrs_.a[i], port_);
            connectAny(addrs_);
            return;
        }
    }

    // Starts a non-blocking connect to the first address that accepts one.
    bool connectAny(const AddrList &addrs) {
        int lastErrno = 0;
        for (int i = 0; i < addrs.n; ++i) {
            const ResolvedAddr &a = addrs.a[i];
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
            setErrno(lastErrno ? lastErrno : ECONNREFUSED);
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
        ::mbedtls_ssl_set_hostname(&ssl_, host_);
        ::mbedtls_ssl_set_bio(&ssl_, this, bioSend, bioRecv, nullptr);
        return true;
    }

    int fd_ = -1;
    bool useTls_ = false;
    bool tlsVerify_ = true;
    bool tlsInit_ = false;
    char host_[kHostMax] = {};
    uint16_t port_ = 0;
    const char *err_ = "";  // a literal, strerror(), or errBuf_
    char errBuf_[128] = {};
    AddrList addrs_;
    State state_ = State::Idle;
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
