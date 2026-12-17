#include "yad/net_proto.hpp"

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

std::string buildHttpGetRequest(const ParsedUrl &url, bool acceptGzip, bool keepAlive) {
    return buildHttpRequest("GET", url, acceptGzip, keepAlive);
}

std::string buildHttpRequest(const char *method,
                             const ParsedUrl &url,
                             bool acceptGzip,
                             bool keepAlive,
                             const std::string &extraHeaders,
                             const std::string &body,
                             const char *contentType) {
    std::string req = std::string(method) + " " + url.path + " HTTP/1.1\r\n";
    req += "Host: " + url.host;
    if ((url.isTls && url.port != 443) || (!url.isTls && url.port != 80)) {
        req += ":" + std::to_string(url.port);
    }
    if (acceptGzip) {
        req += "\r\nAccept-Encoding: gzip";
    }
    req += keepAlive ? "\r\nConnection: keep-alive" : "\r\nConnection: close";
    req += "\r\nUser-Agent: yad/1.0\r\n";
    req += extraHeaders;
    if (!body.empty() || std::string(method) == "POST") {
        if (contentType) req += std::string("Content-Type: ") + contentType + "\r\n";
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n";
    req += body;
    return req;
}

struct HttpResponseParser::GzipCtx {
#ifdef YAD_HAS_ZLIB
    z_stream zs{};
#endif
    bool active = false;
};

HttpResponseParser::HttpResponseParser() = default;

HttpResponseParser::~HttpResponseParser() {
    reset();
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
#ifdef YAD_HAS_ZLIB
    if (gzipCtx_ && gzipCtx_->active) {
        ::inflateEnd(&gzipCtx_->zs);
        gzipCtx_->active = false;
    }
#endif
    if (buf_.capacity() > 4096) {
        std::string().swap(buf_);
    } else {
        buf_.clear();
    }
    std::string().swap(gzRawBuf_);
    chunkState_ = ChunkState::SizeLine;
    chunkRemaining_ = 0;
}

void HttpResponseParser::releaseBuffers() {
    reset();
    std::string().swap(buf_);
}

void HttpResponseParser::emitBody(const char *data,
                                  size_t len,
                                  FunctionRef<void(const char *, size_t)> onBodyChunk) {
    if (!data || len == 0 || !onBodyChunk) return;
    wireBytes_ += len;
    if (!gzipEncoded_) {
        onBodyChunk(data, len);
        return;
    }
#ifdef YAD_HAS_ZLIB
    if (!gzipCtx_) gzipCtx_ = new GzipCtx();
    if (!gzipCtx_->active) {
        gzipCtx_->zs = {};
        if (::inflateInit2(&gzipCtx_->zs, 15 + 16) != Z_OK) {
            state_ = State::Error;
            return;
        }
        gzipCtx_->active = true;
    }
    gzipCtx_->zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data));
    gzipCtx_->zs.avail_in = static_cast<uInt>(len);
    char outBuf[4096];
    while (gzipCtx_->zs.avail_in > 0) {
        gzipCtx_->zs.next_out = reinterpret_cast<Bytef *>(outBuf);
        gzipCtx_->zs.avail_out = sizeof(outBuf);
        const int rc = ::inflate(&gzipCtx_->zs, Z_NO_FLUSH);
        const size_t have = sizeof(outBuf) - gzipCtx_->zs.avail_out;
        if (have > 0) {
            onBodyChunk(outBuf, have);
        }
        if (rc == Z_STREAM_END) {
            ::inflateEnd(&gzipCtx_->zs);
            gzipCtx_->active = false;
            break;
        }
        if (rc != Z_OK && rc != Z_BUF_ERROR) {
            ::inflateEnd(&gzipCtx_->zs);
            gzipCtx_->active = false;
            state_ = State::Error;
            break;
        }
    }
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
        std::string().swap(gzRawBuf_);
        if (!ok) {
            state_ = State::Error;
            return;
        }
    }
#else
    (void)onBodyChunk;
#endif
    if (state_ != State::Error) {
        state_ = State::Done;
    }
}

HttpResponseParser::State HttpResponseParser::feed(
    const char *data,
    size_t len,
    FunctionRef<void(const char *, size_t)> onBodyChunk) {
    if (state_ == State::Done || state_ == State::Error) return state_;
    if (data && len > 0) buf_.append(data, len);

    if (state_ == State::Headers) {
        while (buf_.size() >= 2 && buf_[0] == '\r' && buf_[1] == '\n') {
            buf_.erase(0, 2);
        }
        const size_t hdrEnd = buf_.find("\r\n\r\n");
        if (hdrEnd == std::string::npos) return state_;

        const std::string hdrs = buf_.substr(0, hdrEnd);
        buf_.erase(0, hdrEnd + 4);

        size_t pos = 0;
        bool firstLine = true;
        bodyMode_ = BodyMode::UntilEof;
        while (pos < hdrs.size()) {
            size_t eol = hdrs.find("\r\n", pos);
            if (eol == std::string::npos) eol = hdrs.size();
            const std::string line = hdrs.substr(pos, eol - pos);
            pos = eol + 2;

            if (firstLine) {
                firstLine = false;
                const size_t sp = line.find(' ');
                if (sp != std::string::npos) {
                    statusCode_ = std::atoi(line.c_str() + sp + 1);
                }
                continue;
            }

            const size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            const std::string key = lowerAscii(line.substr(0, colon));
            std::string val = line.substr(colon + 1);
            size_t a = 0;
            while (a < val.size() && (val[a] == ' ' || val[a] == '\t')) ++a;
            val = lowerAscii(val.substr(a));

            if (key == "transfer-encoding" && val.find("chunked") != std::string::npos) {
                bodyMode_ = BodyMode::Chunked;
            } else if (key == "content-length" && bodyMode_ != BodyMode::Chunked) {
                bodyMode_ = BodyMode::ContentLength;
                contentLength_ = static_cast<size_t>(std::strtoull(val.c_str(), nullptr, 10));
            } else if (key == "content-encoding" && val.find("gzip") != std::string::npos) {
                gzipEncoded_ = true;
            } else if (key == "connection" && val.find("close") != std::string::npos) {
                connectionClose_ = true;
            }
        }

        state_ = State::Body;
        if (bodyMode_ == BodyMode::ContentLength && contentLength_ == 0) {
            state_ = State::Done;
            return state_;
        }
    }

    if (state_ == State::Body) {
        if (bodyMode_ == BodyMode::UntilEof) {
            if (!buf_.empty()) {
                emitBody(buf_.data(), buf_.size(), onBodyChunk);
                buf_.clear();
            }
        } else if (bodyMode_ == BodyMode::ContentLength) {
            const size_t need = contentLength_ - bodyReceived_;
            const size_t take = std::min(need, buf_.size());
            if (take > 0) {
                emitBody(buf_.data(), take, onBodyChunk);
                buf_.erase(0, take);
                bodyReceived_ += take;
            }
            if (state_ != State::Error && bodyReceived_ >= contentLength_) {
                finishBody(onBodyChunk);
            }
        } else if (bodyMode_ == BodyMode::Chunked) {
            while (!buf_.empty() && state_ == State::Body) {
                if (chunkState_ == ChunkState::SizeLine) {
                    const size_t eol = buf_.find("\r\n");
                    if (eol == std::string::npos) break;
                    std::string line = buf_.substr(0, eol);
                    buf_.erase(0, eol + 2);
                    const size_t semi = line.find(';');
                    if (semi != std::string::npos) line.resize(semi);
                    chunkRemaining_ = static_cast<size_t>(std::strtoull(line.c_str(), nullptr, 16));
                    if (chunkRemaining_ == 0) {
                        chunkState_ = ChunkState::Trailer;
                    } else {
                        chunkState_ = ChunkState::Data;
                    }
                } else if (chunkState_ == ChunkState::Data) {
                    const size_t take = std::min(chunkRemaining_, buf_.size());
                    if (take == 0) break;
                    emitBody(buf_.data(), take, onBodyChunk);
                    buf_.erase(0, take);
                    chunkRemaining_ -= take;
                    if (chunkRemaining_ == 0) {
                        chunkState_ = ChunkState::CrLfAfterData;
                    }
                } else if (chunkState_ == ChunkState::CrLfAfterData) {
                    if (buf_.size() < 2) break;
                    buf_.erase(0, 2);
                    chunkState_ = ChunkState::SizeLine;
                } else if (chunkState_ == ChunkState::Trailer) {
                    const size_t eol = buf_.find("\r\n");
                    if (eol == std::string::npos) break;
                    buf_.erase(0, eol + 2);
                    if (eol == 0) {
                        finishBody(onBodyChunk);
                        break;
                    }
                }
            }
        }
    }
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
    out.append("GET ").append(url.path).append(" HTTP/1.1\r\nHost: ").append(url.host);
    if ((url.isTls && url.port != 443) || (!url.isTls && url.port != 80)) {
        char port[8];
        std::snprintf(port, sizeof(port), ":%u", static_cast<unsigned>(url.port));
        out.append(port);
    }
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

        if (avail < hdrSize + payloadLen) {
            // Make room for the rest of this frame up front, not in steps as it arrives.
            rxBuf_.reserve(pos + hdrSize + static_cast<size_t>(payloadLen));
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
