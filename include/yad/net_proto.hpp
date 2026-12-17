#pragma once

#include <cstddef>
#include <cstdint>
#include "yad/function_ref.hpp"
#include <string>
#include <string_view>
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
// The body is handed on from the bytes fed, not copied; only the headers are buffered. Its
// buffers keep their capacity across responses.
class HttpResponseParser {
public:
    enum class State { Headers, Body, Done, Error };

    HttpResponseParser();
    ~HttpResponseParser();
    HttpResponseParser(const HttpResponseParser &) = delete;
    HttpResponseParser &operator=(const HttpResponseParser &) = delete;

    void reset();
    // Room for response headers of `bytes` before the first response arrives.
    void reserveHeaders(size_t bytes) { buf_.reserve(bytes); }
    // Readies gzip bodies now (the inflater's state and window, and room for `compressedBytes` of
    // a body where it is inflated whole), so the responses that come need no memory for it.
    void prepareGzip(size_t compressedBytes);
    State feed(const char *data, size_t len, FunctionRef<void(const char *, size_t)> onBodyChunk);
    void finishEof(FunctionRef<void(const char *, size_t)> onBodyChunk = {});

    State state() const { return state_; }
    int statusCode() const { return statusCode_; }
    size_t wireBytesReceived() const { return wireBytes_; }
    // Declared body size once headers are parsed; 0 when unknown (chunked / until EOF).
    size_t contentLength() const { return bodyMode_ == BodyMode::ContentLength ? contentLength_ : 0; }
    bool canKeepAlive() const {
        return state_ == State::Done && bodyMode_ != BodyMode::UntilEof && !connectionClose_ && !extraBytes_;
    }

private:
    enum class BodyMode { Unknown, ContentLength, Chunked, UntilEof };
    struct GzipCtx;
    bool gzipReady();  // with zlib: the inflater, made and set up on first use; false when zlib refuses

    bool parseHeaders();
    void consumeBody(const char *data, size_t len, FunctionRef<void(const char *, size_t)> onBodyChunk);
    void emitBody(const char *data, size_t len, FunctionRef<void(const char *, size_t)> onBodyChunk);
    void finishBody(FunctionRef<void(const char *, size_t)> onBodyChunk);

    State state_ = State::Headers;
    BodyMode bodyMode_ = BodyMode::Unknown;
    int statusCode_ = 0;
    size_t contentLength_ = 0;
    size_t bodyReceived_ = 0;
    size_t wireBytes_ = 0;
    bool gzipEncoded_ = false;
    bool connectionClose_ = false;
    bool extraBytes_ = false;  // bytes past the end of the response
    GzipCtx *gzipCtx_ = nullptr;
    std::string buf_;  // the headers, until their blank line
    uint8_t headerEndMatch_ = 0;  // how much of "\r\n\r\n" the last bytes were
    std::string gzRawBuf_;

    // Chunked decoder state
    enum class ChunkState { SizeLine, Data, CrLfAfterData, Trailer };
    ChunkState chunkState_ = ChunkState::SizeLine;
    size_t chunkRemaining_ = 0;
    bool chunkSizeDigits_ = false;  // the size line has its first hex digit
    bool chunkSizeExt_ = false;     // past the size: whitespace or ";extension" until the line end
    uint8_t crlfLeft_ = 0;
    size_t trailerLineLen_ = 0;
};

// Appends a request to `out`; extraHeaders are zero or more "Name: value\r\n" lines. A non-empty
// body (or a POST) gets a Content-Length, and a Content-Type when given.
void appendHttpRequest(std::string &out,
                       std::string_view method,
                       const ParsedUrl &url,
                       bool acceptGzip,
                       bool keepAlive,
                       std::string_view extraHeaders = {},
                       std::string_view body = {},
                       const char *contentType = nullptr);

// Pure C++ RFC 6455 WebSocket client framer (upgrade handshake + masked TX + RX frames).
class WebSocketFramer {
public:
    enum class State { Handshake, Open, Closed, Error };

    // Back to the handshake; the buffers keep their capacity.
    void reset();
    // Room for messages of `bytes` before the first one arrives (the buffers grow past it if a
    // bigger one comes, and keep that size).
    void reserve(size_t bytes);
    void appendUpgradeRequest(std::string &out, const ParsedUrl &url, const uint8_t random16[16]) const;

    // Feeds incoming bytes. Calls onText(msg) for each complete text message (a view into the
    // receive buffer, valid during the call) and appends any auto-responses (e.g. Pong) to outTx.
    void feed(const char *data, size_t len, FunctionRef<void(std::string_view)> onText, std::string &outTx);

    void appendTextFrame(std::string &out, std::string_view payload, const uint8_t maskKey[4]) const;
    void appendPingFrame(std::string &out, const uint8_t maskKey[4]) const;

    State state() const { return state_; }
    size_t largestMessage() const { return largest_; }  // bytes, since the framer was made

private:
    void appendFrame(std::string &out, uint8_t opcode, std::string_view payload, const uint8_t maskKey[4]) const;

    State state_ = State::Handshake;
    std::string rxBuf_;
    std::string fragBuf_;
    uint8_t fragOpcode_ = 0;
    size_t largest_ = 0;
};

// A fixed table of DNS answers, one entry per host (both platforms' resolvers). Entry has
// char host[] ("" = free), uint64_t usedMs and bool inflight. Returns the host's entry; with
// create, a free or else the least recently used one not being looked up, cleared and named host.
// nullptr when there is none, and for an empty or too long name.
template <typename Entry, size_t Count>
Entry *hostTableEntry(Entry (&table)[Count], std::string_view host, bool create) {
    if (host.empty() || host.size() >= sizeof(Entry::host)) return nullptr;
    Entry *victim = nullptr;
    for (Entry &e : table) {
        if (e.host[0] != '\0' && host == e.host) return &e;
        if (!create || e.inflight) continue;
        if (!victim || (e.host[0] == '\0' && victim->host[0] != '\0') ||
            (victim->host[0] != '\0' && e.usedMs < victim->usedMs)) {
            victim = &e;
        }
    }
    if (!victim) return nullptr;
    *victim = Entry{};
    host.copy(victim->host, host.size());
    return victim;
}

}  // namespace yad
