#include "yad/net_proto.hpp"
#include "yad/text_buf.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef YAD_HAS_ZLIB
#include <zlib.h>
#endif
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

namespace yad {

#ifndef YAD_HAS_ZLIB
namespace {

// Self-contained RFC 1952 (GZIP) + RFC 1951 (DEFLATE) inflator with 9-bit primary lookup table.
struct HuffTable {
    uint16_t fast[512] = {};   // (bitLen << 9) | sym for bitLen <= 9; 0 otherwise
    uint16_t counts[16] = {};
    uint16_t symbols[288] = {};
};

static bool buildHuff(HuffTable &ht, const uint8_t *lens, int numSyms) {
    std::memset(ht.fast, 0, sizeof(ht.fast));
    std::memset(ht.counts, 0, sizeof(ht.counts));
    for (int i = 0; i < numSyms; ++i) {
        if (lens[i] > 15) return false;
        if (lens[i] > 0) ++ht.counts[lens[i]];
    }
    uint16_t offsets[16] = {};
    int nextCode[16] = {};
    int code = 0;
    for (int b = 1; b <= 15; ++b) {
        code = (code + ht.counts[b - 1]) << 1;
        nextCode[b] = code;
        if (b < 15) {
            offsets[b + 1] = static_cast<uint16_t>(offsets[b] + ht.counts[b]);
        }
    }
    for (int i = 0; i < numSyms; ++i) {
        const int len = lens[i];
        if (len == 0) continue;
        ht.symbols[offsets[len]++] = static_cast<uint16_t>(i);
        const int c = nextCode[len]++;
        if (len <= 9) {
            uint32_t rev = 0;
            for (int k = 0; k < len; ++k) {
                rev = (rev << 1) | static_cast<uint32_t>((c >> k) & 1);
            }
            const uint16_t entry = static_cast<uint16_t>((len << 9) | i);
            const uint32_t step = 1u << len;
            for (uint32_t idx = rev; idx < 512u; idx += step) {
                ht.fast[idx] = entry;
            }
        }
    }
    return true;
}

static bool inflateGzipBuffer(const uint8_t *src,
                              size_t len,
                              FunctionRef<void(const char *, size_t)> onChunk) {
    if (!src || len < 18 || src[0] != 0x1F || src[1] != 0x8B || src[2] != 8) return false;
    const uint8_t flg = src[3];
    size_t pos = 10;
    if (flg & 0x04) {
        if (pos + 2 > len) return false;
        const size_t xlen = static_cast<size_t>(src[pos]) | (static_cast<size_t>(src[pos + 1]) << 8);
        pos += 2 + xlen;
    }
    if (flg & 0x08) {
        while (pos < len && src[pos] != 0) ++pos;
        ++pos;
    }
    if (flg & 0x10) {
        while (pos < len && src[pos] != 0) ++pos;
        ++pos;
    }
    if (flg & 0x02) pos += 2;
    if (pos > len) return false;

    uint32_t bitBuf = 0;
    int bitCnt = 0;
    auto refillBits = [&]() {
        while (bitCnt <= 24 && pos < len) {
            bitBuf |= static_cast<uint32_t>(src[pos++]) << bitCnt;
            bitCnt += 8;
        }
    };
    auto readBits = [&](int n, uint32_t &out) -> bool {
        if (bitCnt < n) refillBits();
        if (bitCnt < n) return false;
        out = bitBuf & ((1u << n) - 1u);
        bitBuf >>= n;
        bitCnt -= n;
        return true;
    };
    auto decodeSym = [&](const HuffTable &ht, int &sym) -> bool {
        if (bitCnt < 15) refillBits();
        const uint16_t f = ht.fast[bitBuf & 511u];
        if (f != 0) {
            const int nb = static_cast<int>(f >> 9);
            if (bitCnt >= nb) {
                bitBuf >>= nb;
                bitCnt -= nb;
                sym = static_cast<int>(f & 511u);
                return true;
            }
        }
        int code = 0, first = 0, index = 0;
        for (int b = 1; b <= 15; ++b) {
            if (bitCnt == 0) {
                if (pos >= len) return false;
                bitBuf = src[pos++];
                bitCnt = 8;
            }
            code |= static_cast<int>(bitBuf & 1u);
            bitBuf >>= 1;
            --bitCnt;
            const int cnt = ht.counts[b];
            if (code - cnt < first) {
                sym = ht.symbols[index + (code - first)];
                return true;
            }
            index += cnt;
            first = (first + cnt) << 1;
            code <<= 1;
        }
        return false;
    };

#ifdef ESP_PLATFORM
    static std::vector<uint8_t> s_win;
#else
    thread_local std::vector<uint8_t> s_win;
#endif
    if (s_win.size() != 32768u) {
        s_win.resize(32768u, 0);
    }
    uint8_t *const win = s_win.data();
    size_t wpos = 0;
    // ~9 KB of scratch (3 Huffman tables + output buffer) kept off the task stack: scrapes are
    // inflated from engine.step(), which apps also call mid-frame on a 12-16 KB main stack.
    // Like s_win, this makes the inflater single-threaded, which matches its only caller.
    struct Scratch {
        HuffTable lit, dist, code;
        char out[4096];
    };
    static Scratch *s_scratch = new Scratch();
    char *const outBuf = s_scratch->out;
    size_t outPos = 0;
    auto flushOut = [&]() {
        if (outPos > 0) {
            if (onChunk) onChunk(outBuf, outPos);
            outPos = 0;
        }
    };
    auto emitByte = [&](uint8_t b) {
        win[wpos] = b;
        wpos = (wpos + 1) & 32767u;
        outBuf[outPos++] = static_cast<char>(b);
        if (outPos == sizeof(s_scratch->out)) flushOut();
    };

    static const uint16_t kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t kDistBase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static const uint8_t kCodeOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!readBits(1, bfinal) || !readBits(2, btype)) return false;
        if (btype == 0) {
            const int drop = bitCnt & 7;
            bitBuf >>= drop;
            bitCnt -= drop;
            uint32_t blen = 0, bnlen = 0;
            if (!readBits(16, blen) || !readBits(16, bnlen)) return false;
            if ((blen ^ 0xFFFFu) != bnlen) return false;
            for (uint32_t i = 0; i < blen; ++i) {
                uint32_t b = 0;
                if (!readBits(8, b)) return false;
                emitByte(static_cast<uint8_t>(b));
            }
        } else if (btype == 1 || btype == 2) {
            HuffTable &litHuff = s_scratch->lit;
            HuffTable &distHuff = s_scratch->dist;
            if (btype == 1) {
                uint8_t lens[288];
                for (int i = 0; i <= 143; ++i) lens[i] = 8;
                for (int i = 144; i <= 255; ++i) lens[i] = 9;
                for (int i = 256; i <= 279; ++i) lens[i] = 7;
                for (int i = 280; i <= 287; ++i) lens[i] = 8;
                uint8_t dlens[32];
                std::fill_n(dlens, 32, uint8_t{5});
                buildHuff(litHuff, lens, 288);
                buildHuff(distHuff, dlens, 32);
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!readBits(5, hlit) || !readBits(5, hdist) || !readBits(4, hclen)) return false;
                hlit += 257;
                hdist += 1;
                hclen += 4;
                uint8_t clens[19] = {};
                for (uint32_t i = 0; i < hclen; ++i) {
                    uint32_t v = 0;
                    if (!readBits(3, v)) return false;
                    clens[kCodeOrder[i]] = static_cast<uint8_t>(v);
                }
                HuffTable &codeHuff = s_scratch->code;
                if (!buildHuff(codeHuff, clens, 19)) return false;
                uint8_t lens[320] = {};
                uint32_t idx = 0;
                const uint32_t total = hlit + hdist;
                while (idx < total) {
                    int sym = 0;
                    if (!decodeSym(codeHuff, sym)) return false;
                    if (sym < 16) {
                        lens[idx++] = static_cast<uint8_t>(sym);
                    } else {
                        uint32_t rep = 0;
                        uint8_t fill = 0;
                        if (sym == 16) {
                            if (idx == 0 || !readBits(2, rep)) return false;
                            rep += 3;
                            fill = lens[idx - 1];
                        } else if (sym == 17) {
                            if (!readBits(3, rep)) return false;
                            rep += 3;
                        } else if (sym == 18) {
                            if (!readBits(7, rep)) return false;
                            rep += 11;
                        } else {
                            return false;
                        }
                        if (idx + rep > total) return false;
                        for (uint32_t r = 0; r < rep; ++r) lens[idx++] = fill;
                    }
                }
                if (!buildHuff(litHuff, lens, static_cast<int>(hlit)) ||
                    !buildHuff(distHuff, lens + hlit, static_cast<int>(hdist))) {
                    return false;
                }
            }

            while (true) {
                int sym = 0;
                if (!decodeSym(litHuff, sym)) return false;
                if (sym < 256) {
                    emitByte(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    const int li = sym - 257;
                    if (li < 0 || li >= 29) return false;
                    uint32_t lextra = 0;
                    if (kLenExtra[li] > 0 && !readBits(kLenExtra[li], lextra)) return false;
                    const uint32_t matchLen = kLenBase[li] + lextra;

                    int dsym = 0;
                    if (!decodeSym(distHuff, dsym) || dsym < 0 || dsym >= 30) return false;
                    uint32_t dextra = 0;
                    if (kDistExtra[dsym] > 0 && !readBits(kDistExtra[dsym], dextra)) return false;
                    const uint32_t dist = kDistBase[dsym] + dextra;

                    const size_t srcPos = (wpos - dist) & 32767u;
                    if (dist >= matchLen && wpos + matchLen <= 32768u && srcPos + matchLen <= 32768u &&
                        outPos + matchLen < sizeof(s_scratch->out)) {
                        // Read the source once into the output, then mirror it into the window: with
                        // dist close to 32 KB the window source and destination ranges can overlap.
                        std::memcpy(outBuf + outPos, win + srcPos, matchLen);
                        std::memcpy(win + wpos, outBuf + outPos, matchLen);
                        wpos = (wpos + matchLen) & 32767u;
                        outPos += matchLen;
                    } else {
                        for (uint32_t m = 0; m < matchLen; ++m) {
                            emitByte(win[(wpos - dist) & 32767u]);
                        }
                    }
                }
            }
        } else {
            return false;
        }
    } while (!bfinal);

    flushOut();
    return true;
}

}  // namespace
#endif

static std::string lowerAscii(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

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

// "<method> <path> HTTP/1.1\r\nHost: <host>[:<port>]", the port only when not the default.
static void appendRequestStart(std::string &out, std::string_view method, const ParsedUrl &url) {
    out.append(method).append(" ").append(url.path).append(" HTTP/1.1\r\nHost: ").append(url.host);
    if ((url.isTls && url.port != 443) || (!url.isTls && url.port != 80)) {
        char port[8];
        std::snprintf(port, sizeof(port), ":%u", static_cast<unsigned>(url.port));
        out.append(port);
    }
}

void appendHttpRequest(std::string &out,
                       std::string_view method,
                       const ParsedUrl &url,
                       bool acceptGzip,
                       bool keepAlive,
                       std::string_view extraHeaders,
                       std::string_view body,
                       const char *contentType) {
    appendRequestStart(out, method, url);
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

// gzip of "x": inflating it once makes the inflater allocate what it keeps (state, window).
static const uint8_t kTinyGzip[] = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xff, 0xab,
                                    0x00, 0x00, 0x83, 0x16, 0xdc, 0x8c, 0x01, 0x00, 0x00, 0x00};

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
    inflateGzipBuffer(kTinyGzip, sizeof(kTinyGzip), {});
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
#if defined(CONFIG_SPIRAM)
    if (gzRawBuf_.capacity() < 20480u) {
        // Reserve >16 KB so ESP32-S3 allocates gzRawBuf_ in PSRAM rather than internal SRAM.
        gzRawBuf_.reserve(20480u);
    }
#endif
    gzRawBuf_.append(data, len);
#endif
}

void HttpResponseParser::finishBody(FunctionRef<void(const char *, size_t)> onBodyChunk) {
#ifndef YAD_HAS_ZLIB
    if (gzipEncoded_ && state_ != State::Error) {
        const bool ok = inflateGzipBuffer(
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

namespace {

constexpr size_t kMaxHeaderBytes = 16384;

}  // namespace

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

// ---------------- WebSocketFramer ----------------

// The largest message accepted (Home Assistant's are a few KB; a full state dump is far below).
static constexpr uint64_t kMaxMessageBytes = 4u * 1024u * 1024u;

void WebSocketFramer::reset() {
    state_ = State::Handshake;
    rxBuf_.clear();
    fragBuf_.clear();
    fragOpcode_ = 0;
}

void WebSocketFramer::reserve(size_t bytes) {
    rxBuf_.reserve(bytes + 4096);  // a message plus one more read
}

void WebSocketFramer::appendUpgradeRequest(std::string &out, const ParsedUrl &url, const uint8_t random16[16]) const {
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char key[25];  // 16 bytes in base64
    size_t k = 0;
    for (size_t i = 0; i < 16; i += 3) {
        uint32_t v = static_cast<uint32_t>(random16[i]) << 16;
        if (i + 1 < 16) v |= static_cast<uint32_t>(random16[i + 1]) << 8;
        if (i + 2 < 16) v |= static_cast<uint32_t>(random16[i + 2]);
        key[k++] = kTbl[(v >> 18) & 0x3F];
        key[k++] = kTbl[(v >> 12) & 0x3F];
        key[k++] = (i + 1 < 16) ? kTbl[(v >> 6) & 0x3F] : '=';
        key[k++] = (i + 2 < 16) ? kTbl[v & 0x3F] : '=';
    }
    key[k] = '\0';
    appendRequestStart(out, "GET", url);
    out.append("\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ")
        .append(key)
        .append("\r\nSec-WebSocket-Version: 13\r\n\r\n");
}

void WebSocketFramer::appendFrame(std::string &out, uint8_t opcode, std::string_view payload,
                                  const uint8_t maskKey[4]) const {
    out.push_back(static_cast<char>(0x80u | (opcode & 0x0Fu)));
    const uint64_t len = payload.size();
    if (len < 126) {
        out.push_back(static_cast<char>(0x80u | static_cast<uint8_t>(len)));
    } else if (len <= 0xFFFFu) {
        out.push_back(static_cast<char>(0x80u | 126u));
        out.push_back(static_cast<char>((len >> 8) & 0xFF));
        out.push_back(static_cast<char>(len & 0xFF));
    } else {
        out.push_back(static_cast<char>(0x80u | 127u));
        for (int shift = 56; shift >= 0; shift -= 8) {
            out.push_back(static_cast<char>((len >> shift) & 0xFF));
        }
    }
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>(maskKey[i]));
    for (size_t i = 0; i < payload.size(); ++i) {
        out.push_back(static_cast<char>(static_cast<uint8_t>(payload[i]) ^ maskKey[i & 3u]));
    }
}

void WebSocketFramer::appendTextFrame(std::string &out, std::string_view payload, const uint8_t maskKey[4]) const {
    appendFrame(out, 0x1, payload, maskKey);
}

void WebSocketFramer::appendPingFrame(std::string &out, const uint8_t maskKey[4]) const {
    appendFrame(out, 0x9, {}, maskKey);
}

void WebSocketFramer::feed(const char *data,
                           size_t len,
                           FunctionRef<void(std::string_view)> onText,
                           std::string &outTx) {
    if (state_ == State::Closed || state_ == State::Error) return;
    if (data && len > 0) rxBuf_.append(data, len);

    if (state_ == State::Handshake) {
        const size_t hdrEnd = rxBuf_.find("\r\n\r\n");
        if (hdrEnd == std::string::npos) return;
        // "HTTP/1.1 101 Switching Protocols"
        const std::string_view status = std::string_view(rxBuf_).substr(0, rxBuf_.find("\r\n"));
        const bool switched = status.find(" 101") != std::string_view::npos;
        rxBuf_.erase(0, hdrEnd + 4);
        if (!switched) {
            state_ = State::Error;
            return;
        }
        state_ = State::Open;
    }

    // Frames are handled in place; the consumed bytes are dropped once, at the end.
    size_t pos = 0;
    while (state_ == State::Open && rxBuf_.size() - pos >= 2) {
        char *f = &rxBuf_[pos];
        const size_t avail = rxBuf_.size() - pos;
        const uint8_t b0 = static_cast<uint8_t>(f[0]);
        const uint8_t b1 = static_cast<uint8_t>(f[1]);
        const bool fin = (b0 & 0x80u) != 0;
        const uint8_t opcode = b0 & 0x0Fu;
        const bool masked = (b1 & 0x80u) != 0;
        uint64_t payloadLen = b1 & 0x7Fu;
        size_t hdrSize = 2;

        if (payloadLen == 126) {
            if (avail < 4) break;
            payloadLen = (static_cast<uint64_t>(static_cast<uint8_t>(f[2])) << 8) |
                         static_cast<uint64_t>(static_cast<uint8_t>(f[3]));
            hdrSize = 4;
        } else if (payloadLen == 127) {
            if (avail < 10) break;
            payloadLen = 0;
            for (int i = 0; i < 8; ++i) {
                payloadLen = (payloadLen << 8) | static_cast<uint8_t>(f[2 + i]);
            }
            hdrSize = 10;
        }

        uint8_t maskKey[4] = {0, 0, 0, 0};
        if (masked) {
            if (avail < hdrSize + 4) break;
            for (int i = 0; i < 4; ++i) maskKey[i] = static_cast<uint8_t>(f[hdrSize + i]);
            hdrSize += 4;
        }

        // No message yad reads comes near this; anything bigger (or a length with the reserved top
        // bit) is a broken or hostile stream, and must not wrap the size arithmetic below.
        if (payloadLen > kMaxMessageBytes) {
            state_ = State::Error;
            break;
        }
        if (avail - hdrSize < payloadLen) {
            // Make room for the rest of this frame up front, not in steps as it arrives.
            if (pos > 0) {
                rxBuf_.erase(0, pos);
                pos = 0;
            }
            rxBuf_.reserve(hdrSize + static_cast<size_t>(payloadLen));
            break;
        }

        char *payloadData = f + hdrSize;
        const size_t payloadSize = static_cast<size_t>(payloadLen);
        pos += hdrSize + payloadSize;
        if (masked) {
            for (size_t i = 0; i < payloadSize; ++i) {
                payloadData[i] = static_cast<char>(static_cast<uint8_t>(payloadData[i]) ^ maskKey[i & 3u]);
            }
        }
        const std::string_view payload(payloadData, payloadSize);

        if (opcode == 0x8) {
            state_ = State::Closed;
            break;
        } else if (opcode == 0x9) {
            const uint8_t kMask[4] = {0x12, 0x34, 0x56, 0x78};
            appendFrame(outTx, 0xA, payload, kMask);
        } else if (opcode == 0xA) {
            // Pong ignored
        } else if (opcode == 0x1 || opcode == 0x2) {
            if (fin) {
                largest_ = std::max(largest_, payloadSize);
                if (opcode == 0x1 && onText) onText(payload);
            } else {
                fragOpcode_ = opcode;
                fragBuf_.assign(payload.data(), payload.size());
            }
        } else if (opcode == 0x0) {
            if (fragBuf_.size() + payload.size() > kMaxMessageBytes) {
                state_ = State::Error;
                break;
            }
            fragBuf_.append(payload.data(), payload.size());
            if (fin) {
                largest_ = std::max(largest_, fragBuf_.size());
                if (fragOpcode_ == 0x1 && onText) onText(fragBuf_);
                fragBuf_.clear();
                fragOpcode_ = 0;
            }
        }
    }
    rxBuf_.erase(0, pos);
}

}  // namespace yad
