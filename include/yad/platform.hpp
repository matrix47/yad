#pragma once

#include "yad/types.hpp"
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string>
#include <string_view>

namespace yad {

class ITcpTlsStream {
public:
    enum class State { Idle, Connecting, Handshaking, Open, Error };

    virtual ~ITcpTlsStream() = default;

    // Reusable: a stream is created once and connected again after close().
    virtual bool beginConnect(std::string_view host, uint16_t port, bool useTls, bool tlsVerify) = 0;
    // Advances non-blocking DNS/connect/TLS handshake.
    virtual State pollConnect() = 0;
    // Returns >0 bytes read, 0 if would-block, -1 on EOF/error.
    virtual int read(uint8_t *buf, size_t maxLen) = 0;
    // Returns >=0 bytes written (0 if would-block), -1 on error.
    virtual int write(const uint8_t *buf, size_t len) = 0;
    virtual void close() = 0;
    virtual State state() const = 0;
    // What went wrong last ("" for nothing), valid until the stream is used again.
    virtual const char *lastError() const = 0;
};

class ILocalSysProvider {
public:
    virtual ~ILocalSysProvider() = default;
    virtual void sample(Snapshot &outSnapshot) = 0;
    // Disk sums the cards show (see DiskSum).
    virtual void setDiskSums(const std::vector<DiskSum> & /*sums*/) {}
};

struct PipeWireErrorCounts {
    bool connected = false;
    uint32_t out1m = 0;
    uint32_t out10m = 0;
    uint32_t outTotal = 0;
    uint32_t in1m = 0;
    uint32_t in10m = 0;
    uint32_t inTotal = 0;
};

class IPipeWireProvider {
public:
    virtual ~IPipeWireProvider() = default;
    virtual PipeWireErrorCounts queryErrors(std::string_view outMatch, std::string_view inMatch) = 0;
    virtual void resetErrors(std::string_view outMatch, std::string_view inMatch) = 0;
};

class IPlatform {
public:
    virtual ~IPlatform() = default;

    virtual std::unique_ptr<ITcpTlsStream> createStream() = 0;
    virtual std::unique_ptr<ILocalSysProvider> createLocalSysProvider() { return nullptr; }
    virtual std::unique_ptr<IPipeWireProvider> createPipeWireProvider() { return nullptr; }

    virtual uint64_t nowMs() const = 0;
    virtual std::time_t nowWallSec() const = 0;
    virtual uint64_t nowWallMs() const {
        return static_cast<uint64_t>(nowWallSec()) * 1000ULL;
    }
    virtual void fillRandom(uint8_t *buf, size_t len) = 0;
    virtual std::string resolveEnv(const std::string &name) const = 0;
    virtual std::string readFileText(const std::string &path) const = 0;

    // Platform memory/network policies (defaults suit desktop/hosted targets).
    virtual PixelAllocator pixelAllocator() const { return {}; }
    virtual bool preferScrapeGzip() const { return true; }
    virtual size_t gzipBufferReserve() const { return 20480u; }
};

}  // namespace yad
