#include "net_internal.hpp"

#ifndef YAD_HAS_ZLIB

#include <algorithm>
#include <cstring>

namespace yad::detail {

namespace {

// Self-contained RFC 1952 (GZIP) + RFC 1951 (DEFLATE) inflator with 9-bit primary lookup table.
struct HuffTable {
    uint16_t fast[512] = {};   // (bitLen << 9) | sym for bitLen <= 9; 0 otherwise
    uint16_t counts[16] = {};
    uint16_t symbols[288] = {};
};

bool buildHuff(HuffTable &ht, const uint8_t *lens, int numSyms) {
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

}  // namespace

bool inflateGzipBuffer(const uint8_t *src, size_t len, FunctionRef<void(const char *, size_t)> onChunk) {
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

    // ~41 KB of scratch (32 KB sliding window + 3 Huffman tables + output buffer) kept off the
    // task stack: scrapes are inflated from engine.step(), which apps also call mid-frame on a
    // 12-16 KB main stack. Single-threaded, matching its only caller.
    struct Scratch {
        uint8_t win[32768];
        HuffTable lit, dist, code;
        char out[4096];
    };
    static Scratch *s_scratch = new Scratch();
    uint8_t *const win = s_scratch->win;
    size_t wpos = 0;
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

}  // namespace yad::detail

#endif
