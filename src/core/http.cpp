#include "net_internal.hpp"
#include "yad/text_buf.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#ifdef YAD_HAS_ZLIB
#include <zlib.h>
#endif

namespace yad {

namespace {

std::string lowerAscii(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// gzip of "x": inflating it once makes the inflater allocate what it keeps (state, window).
const uint8_t kTinyGzip[] = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xff, 0xab,
                             0x00, 0x00, 0x83, 0x16, 0xdc, 0x8c, 0x01, 0x00, 0x00, 0x00};

constexpr size_t kMaxHeaderBytes = 16384;

}  // namespace

namespace detail {

void appendRequestStart(std::string &out, std::string_view method, const ParsedUrl &url) {
    out.append(method).append(" ").append(url.path).append(" HTTP/1.1\r\nHost: ").append(url.host);
    if ((url.isTls && url.port != 443) || (!url.isTls && url.port != 80)) {
        char port[8];
        std::snprintf(port, sizeof(port), ":%u", static_cast<unsigned>(url.port));
        out.append(port);
    }
}

}  // namespace detail

ParsedUrl ParsedUrl::parse(const std::string &raw, bool forWebSocket) {
    ParsedUrl out;
    const size_t schemeEnd = raw.find("://");
    if (schemeEnd == std::string::npos) return out;

    out.scheme = lowerAscii(raw.substr(0, schemeEnd));
    if (forWebSocket) {
        if (out.scheme == "https") out.scheme = "wss";
        else if (out.scheme == "http") out.scheme = "ws";
    }

    if (out.scheme == "https" || out.scheme == "wss") {
        out.isTls = true;
        out.port = 443;
    } else if (out.scheme == "http" || out.scheme == "ws") {
        out.isTls = false;
        out.port = 80;
    } else {
        return out;
    }

    size_t hostStart = schemeEnd + 3;
    size_t pathStart = raw.find('/', hostStart);
    std::string authority;
    if (pathStart == std::string::npos) {
        authority = raw.substr(hostStart);
        out.path = "/";
    } else {
        authority = raw.substr(hostStart, pathStart - hostStart);
        out.path = raw.substr(pathStart);
        if (out.path.empty()) out.path = "/";
    }

    if (authority.empty()) return out;

    // Handle IPv6 [::1]:port or host:port
    if (authority[0] == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos) return out;
        out.host = authority.substr(1, close - 1);
        if (close + 1 < authority.size() && authority[close + 1] == ':') {
            out.port = static_cast<uint16_t>(std::atoi(authority.c_str() + close + 2));
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            out.host = authority.substr(0, colon);
            const int p = std::atoi(authority.c_str() + colon + 1);
            if (p <= 0 || p > 65535) return out;
            out.port = static_cast<uint16_t>(p);
        } else {
            out.host = authority;
        }
    }

    out.valid = !out.host.empty();
    return out;
}

void appendHttpRequest(std::string &out,
                       std::string_view method,
                       const ParsedUrl &url,
                       bool acceptGzip,
                       bool keepAlive,
                       std::string_view extraHeaders,
                       std::string_view body,
                       const char *contentType) {
    detail::appendRequestStart(out, method, url);
    char num[24];
    if (acceptGzip) out.append("\r\nAccept-Encoding: gzip");
    out.append(keepAlive ? "\r\nConnection: keep-alive" : "\r\nConnection: close");
    out.append("\r\nUser-Agent: yad/1.0\r\n");
    out.append(extraHeaders);
    if (!body.empty() || method == "POST") {
        if (contentType) out.append("Content-Type: ").append(contentType).append("\r\n");
        std::snprintf(num, sizeof(num), "%zu", body.size());
        out.append("Content-Length: ").append(num).append("\r\n");
    }
    out.append("\r\n");
    out.append(body);
}

struct HttpResponseParser::GzipCtx {
#ifdef YAD_HAS_ZLIB
    z_stream zs{};
    bool inited = false;  // inflateInit2 done; reused with inflateReset
#endif
    bool active = false;  // in the middle of a body
    bool done = false;    // the body's gzip stream reached its end
};

#ifdef YAD_HAS_ZLIB
bool HttpResponseParser::gzipReady() {
    if (!gzipCtx_) gzipCtx_ = new GzipCtx();
    if (!gzipCtx_->inited) {
        if (::inflateInit2(&gzipCtx_->zs, 15 + 16) != Z_OK) return false;
        gzipCtx_->inited = true;
    }
    return true;
}
#endif

HttpResponseParser::HttpResponseParser() { buf_.reserve(320); }  // a node_exporter reply's headers

HttpResponseParser::~HttpResponseParser() {
#ifdef YAD_HAS_ZLIB
    if (gzipCtx_ && gzipCtx_->inited) ::inflateEnd(&gzipCtx_->zs);
#endif
    delete gzipCtx_;
    gzipCtx_ = nullptr;
}

void HttpResponseParser::reset() {
    state_ = State::Headers;
    bodyMode_ = BodyMode::Unknown;
    statusCode_ = 0;
    contentLength_ = 0;
    bodyReceived_ = 0;
    wireBytes_ = 0;
    gzipEncoded_ = false;
    connectionClose_ = false;
    extraBytes_ = false;
#ifdef YAD_HAS_ZLIB
    if (gzipCtx_ && gzipCtx_->active) {
        ::inflateReset(&gzipCtx_->zs);
        gzipCtx_->active = false;
    }
    if (gzipCtx_) gzipCtx_->done = false;
#endif
    buf_.clear();
    headerEndMatch_ = 0;
    gzRawBuf_.clear();
    chunkState_ = ChunkState::SizeLine;
    chunkRemaining_ = 0;
    chunkSizeDigits_ = false;
    chunkSizeExt_ = false;
    crlfLeft_ = 0;
    trailerLineLen_ = 0;
}

void HttpResponseParser::prepareGzip(size_t compressedBytes) {
#ifdef YAD_HAS_ZLIB
    (void)compressedBytes;
    if (!gzipReady()) return;
    // zlib allocates its window on the first output.
    char out[16];
    gzipCtx_->zs.next_in = const_cast<Bytef *>(kTinyGzip);
    gzipCtx_->zs.avail_in = sizeof(kTinyGzip);
    gzipCtx_->zs.next_out = reinterpret_cast<Bytef *>(out);
    gzipCtx_->zs.avail_out = sizeof(out);
    ::inflate(&gzipCtx_->zs, Z_NO_FLUSH);
    ::inflateReset(&gzipCtx_->zs);
    gzipCtx_->active = false;
#else
    gzRawBuf_.reserve(compressedBytes);
    detail::inflateGzipBuffer(kTinyGzip, sizeof(kTinyGzip), {});
#endif
}

void HttpResponseParser::emitBody(const char *data,
                                  size_t len,
                                  FunctionRef<void(const char *, size_t)> onBodyChunk) {
    if (!data || len == 0) return;
    wireBytes_ += len;
    if (!gzipEncoded_) {
        if (onBodyChunk) onBodyChunk(data, len);
        return;
    }
#ifdef YAD_HAS_ZLIB
    if (!gzipReady()) {  // (made here without prepareGzip)
        state_ = State::Error;
        return;
    }
    if (gzipCtx_->done) return;  // bytes after the end of the stream
    gzipCtx_->active = true;
    gzipCtx_->zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data));
    gzipCtx_->zs.avail_in = static_cast<uInt>(len);
    char outBuf[4096];
    // Until the input is used up and zlib has nothing more to give: a full output buffer means
    // there may be more output pending even when the input is gone.
    int rc = Z_OK;
    do {
        gzipCtx_->zs.next_out = reinterpret_cast<Bytef *>(outBuf);
        gzipCtx_->zs.avail_out = sizeof(outBuf);
        rc = ::inflate(&gzipCtx_->zs, Z_NO_FLUSH);
        const size_t have = sizeof(outBuf) - gzipCtx_->zs.avail_out;
        if (have > 0 && onBodyChunk) onBodyChunk(outBuf, have);
        if (rc == Z_STREAM_END) {
            ::inflateReset(&gzipCtx_->zs);
            gzipCtx_->active = false;
            gzipCtx_->done = true;
            break;
        }
        if (rc != Z_OK && rc != Z_BUF_ERROR) {
            ::inflateReset(&gzipCtx_->zs);
            gzipCtx_->active = false;
            state_ = State::Error;
            break;
        }
    } while (rc == Z_OK && (gzipCtx_->zs.avail_in > 0 || gzipCtx_->zs.avail_out == 0));
#else
    if (gzRawBuf_.size() + len > 262144u) {
        state_ = State::Error;
        return;
    }
    gzRawBuf_.append(data, len);
#endif
}

void HttpResponseParser::finishBody(FunctionRef<void(const char *, size_t)> onBodyChunk) {
#ifndef YAD_HAS_ZLIB
    if (gzipEncoded_ && state_ != State::Error) {
        const bool ok = detail::inflateGzipBuffer(
            reinterpret_cast<const uint8_t *>(gzRawBuf_.data()), gzRawBuf_.size(), onBodyChunk);
        gzRawBuf_.clear();
        if (!ok) {
            state_ = State::Error;
            return;
        }
    }
#else
    (void)onBodyChunk;
    // A gzip body that stopped before the end of its stream is truncated.
    if (gzipEncoded_ && state_ != State::Error && wireBytes_ > 0 && !(gzipCtx_ && gzipCtx_->done)) {
        if (gzipCtx_ && gzipCtx_->active) {
            ::inflateReset(&gzipCtx_->zs);
            gzipCtx_->active = false;
        }
        state_ = State::Error;
        return;
    }
#endif
    if (state_ != State::Error) {
        state_ = State::Done;
    }
}

// The status line and headers in buf_ (without their blank line).
bool HttpResponseParser::parseHeaders() {
    std::string_view hdrs(buf_);
    hdrs.remove_suffix(4);  // "\r\n\r\n"
    while (hdrs.size() >= 2 && hdrs[0] == '\r' && hdrs[1] == '\n') hdrs.remove_prefix(2);
    bodyMode_ = BodyMode::UntilEof;
    bool firstLine = true;
    while (!hdrs.empty()) {
        size_t eol = hdrs.find("\r\n");
        if (eol == std::string_view::npos) eol = hdrs.size();
        const std::string_view line = hdrs.substr(0, eol);
        hdrs.remove_prefix(std::min(hdrs.size(), eol + 2));

        if (firstLine) {
            firstLine = false;
            // "HTTP/1.1 200 OK": exactly three digits.
            const size_t sp = line.find(' ');
            if (sp == std::string_view::npos || line.size() < sp + 4) return false;
            int code = 0;
            for (size_t i = sp + 1; i < sp + 4; ++i) {
                if (line[i] < '0' || line[i] > '9') return false;
                code = code * 10 + (line[i] - '0');
            }
            if (line.size() > sp + 4 && line[sp + 4] != ' ') return false;
            statusCode_ = code;
            continue;
        }

        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string_view key = line.substr(0, colon);
        std::string_view val = line.substr(colon + 1);
        while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);

        if (equalsNoCase(key, "transfer-encoding") && containsNoCase(val, "chunked")) {
            bodyMode_ = BodyMode::Chunked;
        } else if (equalsNoCase(key, "content-length") && bodyMode_ != BodyMode::Chunked) {
            bodyMode_ = BodyMode::ContentLength;
            while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.remove_suffix(1);
            if (val.empty()) return false;
            size_t n = 0;
            for (const char c : val) {
                if (c < '0' || c > '9') return false;
                const size_t d = static_cast<size_t>(c - '0');
                if (n > (SIZE_MAX - d) / 10) return false;
                n = n * 10 + d;
            }
            contentLength_ = n;
        } else if (equalsNoCase(key, "content-encoding") && containsNoCase(val, "gzip")) {
            gzipEncoded_ = true;
        } else if (equalsNoCase(key, "connection") && containsNoCase(val, "close")) {
            connectionClose_ = true;
        }
    }
    return true;
}

void HttpResponseParser::consumeBody(const char *p, size_t n, FunctionRef<void(const char *, size_t)> onBodyChunk) {
    if (bodyMode_ == BodyMode::UntilEof) {
        if (n > 0) emitBody(p, n, onBodyChunk);
        return;
    }
    if (bodyMode_ == BodyMode::ContentLength) {
        const size_t take = std::min(contentLength_ - bodyReceived_, n);
        if (take > 0) {
            emitBody(p, take, onBodyChunk);
            bodyReceived_ += take;
        }
        if (state_ != State::Error && bodyReceived_ >= contentLength_) {
            finishBody(onBodyChunk);
            if (n > take) extraBytes_ = true;
        }
        return;
    }
    // Chunked
    size_t i = 0;
    while (i < n && state_ == State::Body) {
        switch (chunkState_) {
            case ChunkState::SizeLine: {
                // Hex digits, then optional whitespace and ";extensions" (skipped), then CRLF.
                const char c = p[i++];
                if (c == '\n') {
                    if (!chunkSizeDigits_) {
                        state_ = State::Error;
                        break;
                    }
                    chunkSizeDigits_ = false;
                    chunkSizeExt_ = false;
                    trailerLineLen_ = 0;
                    chunkState_ = chunkRemaining_ == 0 ? ChunkState::Trailer : ChunkState::Data;
                } else if (c == '\r' || chunkSizeExt_) {
                    // the line end, or an extension
                } else if (c == ';' || ((c == ' ' || c == '\t') && chunkSizeDigits_)) {
                    chunkSizeExt_ = true;
                } else {
                    int d = -1;
                    if (c >= '0' && c <= '9') d = c - '0';
                    else if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
                    else if (c >= 'A' && c <= 'F') d = 10 + (c - 'A');
                    if (d < 0 || chunkRemaining_ > (SIZE_MAX - static_cast<size_t>(d)) / 16) {
                        state_ = State::Error;
                        break;
                    }
                    chunkRemaining_ = chunkRemaining_ * 16 + static_cast<size_t>(d);
                    chunkSizeDigits_ = true;
                }
                break;
            }
            case ChunkState::Data: {
                const size_t take = std::min(chunkRemaining_, n - i);
                emitBody(p + i, take, onBodyChunk);
                i += take;
                chunkRemaining_ -= take;
                if (chunkRemaining_ == 0) {
                    chunkState_ = ChunkState::CrLfAfterData;
                    crlfLeft_ = 2;
                }
                break;
            }
            case ChunkState::CrLfAfterData: {
                // CRLF (or a bare LF) after the chunk's data.
                const char c = p[i++];
                if (c == '\r' && crlfLeft_ == 2) {
                    crlfLeft_ = 1;
                } else if (c == '\n') {
                    crlfLeft_ = 0;
                    chunkState_ = ChunkState::SizeLine;
                } else {
                    state_ = State::Error;
                }
                break;
            }
            case ChunkState::Trailer: {
                const char c = p[i++];
                if (c == '\n') {
                    if (trailerLineLen_ == 0) finishBody(onBodyChunk);
                    trailerLineLen_ = 0;
                } else if (c != '\r') {
                    ++trailerLineLen_;
                }
                break;
            }
        }
    }
    if (state_ != State::Body && i < n) extraBytes_ = true;
}

HttpResponseParser::State HttpResponseParser::feed(
    const char *data,
    size_t len,
    FunctionRef<void(const char *, size_t)> onBodyChunk) {
    if (!data) len = 0;
    if (state_ == State::Done || state_ == State::Error) {
        if (len > 0) extraBytes_ = true;  // more than the response: not a connection to reuse
        return state_;
    }

    if (state_ == State::Headers) {
        // Up to the blank line that ends the headers, which may be split across reads.
        static constexpr char kEnd[] = "\r\n\r\n";
        size_t i = 0;
        for (;;) {
            const size_t from = i;
            while (i < len && headerEndMatch_ < 4) {
                const char c = data[i++];
                if (c == kEnd[headerEndMatch_]) ++headerEndMatch_;
                else headerEndMatch_ = (c == '\r') ? 1 : 0;
            }
            if (buf_.size() + (i - from) > kMaxHeaderBytes) {
                state_ = State::Error;
                return state_;
            }
            buf_.append(data + from, i - from);
            if (headerEndMatch_ < 4) return state_;
            // Only line ends so far (left after an earlier response): not the headers yet.
            if (buf_.find_first_not_of("\r\n") == std::string::npos) {
                buf_.clear();
                headerEndMatch_ = 0;
                continue;
            }
            break;
        }
        const bool headersOk = parseHeaders();
        buf_.clear();
        if (!headersOk) {
            state_ = State::Error;
            return state_;
        }
        data += i;
        len -= i;
        state_ = State::Body;
        if (bodyMode_ == BodyMode::ContentLength && contentLength_ == 0) {
            state_ = State::Done;
            if (len > 0) extraBytes_ = true;
            return state_;
        }
    }

    if (state_ == State::Body) consumeBody(data, len, onBodyChunk);
    return state_;
}

void HttpResponseParser::finishEof(FunctionRef<void(const char *, size_t)> onBodyChunk) {
    if (state_ == State::Body && bodyMode_ == BodyMode::UntilEof) {
        finishBody(onBodyChunk);
    } else if (state_ != State::Done) {
        state_ = State::Error;
    }
}

}  // namespace yad
