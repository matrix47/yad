#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace yad {

struct ParsedUrl {
    std::string scheme;  // "http", "https", "ws", "wss"
    std::string host;
    uint16_t port = 80;
    std::string path = "/";  // includes query string
    bool isTls = false;
    bool valid = false;

    static ParsedUrl parse(const std::string &raw, bool forWebSocket = false);
};

// Pure C++ streaming HTTP/1.1 response parser (supports Content-Length, Transfer-Encoding: chunked, EOF, and optional gzip).
class HttpResponseParser {
public:
    enum class State { Headers, Body, Done, Error };

    HttpResponseParser();
    ~HttpResponseParser();
    HttpResponseParser(const HttpResponseParser &) = delete;
    HttpResponseParser &operator=(const HttpResponseParser &) = delete;

    void reset();
    // reset() plus freeing the header/line buffer it keeps for reuse (for an idle connection).
    void releaseBuffers();
    State feed(const char *data, size_t len, const std::function<void(const char *, size_t)> &onBodyChunk);
    void finishEof(const std::function<void(const char *, size_t)> &onBodyChunk = {});

    State state() const { return state_; }
    int statusCode() const { return statusCode_; }
    size_t wireBytesReceived() const { return wireBytes_; }
    // Declared body size once headers are parsed; 0 when unknown (chunked / until EOF).
    size_t contentLength() const { return bodyMode_ == BodyMode::ContentLength ? contentLength_ : 0; }
    bool canKeepAlive() const {
        return state_ == State::Done && bodyMode_ != BodyMode::UntilEof && !connectionClose_ && buf_.empty();
    }

private:
    enum class BodyMode { Unknown, ContentLength, Chunked, UntilEof };
    struct GzipCtx;

    void emitBody(const char *data, size_t len, const std::function<void(const char *, size_t)> &onBodyChunk);
    void finishBody(const std::function<void(const char *, size_t)> &onBodyChunk);

    State state_ = State::Headers;
    BodyMode bodyMode_ = BodyMode::Unknown;
    int statusCode_ = 0;
    size_t contentLength_ = 0;
    size_t bodyReceived_ = 0;
    size_t wireBytes_ = 0;
    bool gzipEncoded_ = false;
    bool connectionClose_ = false;
    GzipCtx *gzipCtx_ = nullptr;
    std::string buf_;
    std::string gzRawBuf_;

    // Chunked decoder state
    enum class ChunkState { SizeLine, Data, CrLfAfterData, Trailer };
    ChunkState chunkState_ = ChunkState::SizeLine;
    size_t chunkRemaining_ = 0;
};

std::string buildHttpGetRequest(const ParsedUrl &url, bool acceptGzip = false, bool keepAlive = true);
// Generic request; extraHeaders are zero or more "Name: value\r\n" lines. A non-empty body gets a
// Content-Length (and Content-Type when given).
std::string buildHttpRequest(const char *method,
                             const ParsedUrl &url,
                             bool acceptGzip,
                             bool keepAlive,
                             const std::string &extraHeaders = {},
                             const std::string &body = {},
                             const char *contentType = nullptr);

// Pure C++ RFC 6455 WebSocket client framer (upgrade handshake + masked TX + RX frames).
class WebSocketFramer {
public:
    enum class State { Handshake, Open, Closed, Error };

    void reset();
    std::string buildUpgradeRequest(const ParsedUrl &url, const uint8_t random16[16]);

    // Feeds incoming bytes. Calls onText(msg) for complete text frames and appends any auto-responses (e.g. Pong) to outTx.
    void feed(const char *data,
              size_t len,
              const std::function<void(const std::string &)> &onText,
              std::string &outTx);

    std::string encodeTextFrame(const std::string &payload, const uint8_t maskKey[4]) const;
    std::string encodePongFrame(const std::string &payload, const uint8_t maskKey[4]) const;
    std::string encodePingFrame(const uint8_t maskKey[4]) const;

    State state() const { return state_; }

private:
    std::string encodeFrame(uint8_t opcode, const std::string &payload, const uint8_t maskKey[4]) const;

    State state_ = State::Handshake;
    std::string rxBuf_;
    std::string fragBuf_;
    uint8_t fragOpcode_ = 0;
};

}  // namespace yad
