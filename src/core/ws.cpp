#include "net_internal.hpp"

#include <algorithm>

namespace yad {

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
    detail::appendRequestStart(out, "GET", url);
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
