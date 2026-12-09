#pragma once

#include "yad/image.hpp"
#include "yad/types.hpp"
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string>

namespace yad {

class ITcpTlsStream {
public:
    enum class State { Idle, Connecting, Handshaking, Open, Error };

    virtual ~ITcpTlsStream() = default;

    virtual bool beginConnect(const std::string &host, uint16_t port, bool useTls, bool tlsVerify) = 0;
    // Advances non-blocking DNS/connect/TLS handshake.
    virtual State pollConnect() = 0;
    // Returns >0 bytes read, 0 if would-block, -1 on EOF/error.
    virtual int read(uint8_t *buf, size_t maxLen) = 0;
    // Returns >=0 bytes written (0 if would-block), -1 on error.
    virtual int write(const uint8_t *buf, size_t len) = 0;
    virtual void close() = 0;
    virtual State state() const = 0;
    virtual std::string lastError() const = 0;
};

class ILocalSysProvider {
public:
    virtual ~ILocalSysProvider() = default;
    virtual void sample(Snapshot &outSnapshot) = 0;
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
    virtual PipeWireErrorCounts queryErrors(const std::string &outMatch,
                                            const std::string &inMatch) = 0;
    virtual void resetErrors(const std::string &outMatch,
                             const std::string &inMatch) = 0;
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

    // Largest single block a general (malloc/operator new) allocation can get right now. Big,
    // data-sized buffers check it first: with exceptions disabled a failed operator new aborts.
    virtual size_t largestFreeBlock() const { return SIZE_MAX; }

    // Decode a JPEG scaled to exactly outW x outH (callers keep the aspect ratio and pass multiples
    // of 8). Returns false with `err` set when unsupported or on failure. `data` holds `len` bytes in a
    // buffer of `capacity` bytes (>= len) that the decoder may use as scratch; its content is lost.
    virtual bool decodeJpeg(uint8_t *data, size_t len, size_t capacity, int outW, int outH, Image565 &out,
                            std::string &err) {
        (void)data; (void)len; (void)capacity; (void)outW; (void)outH; (void)out;
        err = "no JPEG decoder on this platform";
        return false;
    }
};

}  // namespace yad
