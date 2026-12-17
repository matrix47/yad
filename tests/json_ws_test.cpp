// The in-place JSON reader (yad/json_view.hpp) and the WebSocket framer (yad/net_proto.hpp).

#include "yad/json_view.hpp"
#include "yad/net_proto.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace yad;

static int g_failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++g_failures;
    }
}

static void testJson() {
    const json::Value doc = json::parse(
        R"( {"a": 1.5e2, "b": [true, false, null, -0.25], "s": "x\"y\\z°😀\n",)"
        R"( "o": {"k": {"deep": [[], {}]}}, "e": "", "escA": 7} )");
    check(doc.isObject(), "root is an object");
    check(doc.get("a").isNumber() && doc.get("a").number() == 150.0, "number with exponent");
    int items = 0;
    bool sawTrue = false;
    doc.get("b").forEachItem([&](const json::Value &v) {
        ++items;
        if (v.isTrue()) sawTrue = true;
    });
    check(items == 4 && sawTrue, "array items");
    char buf[64];
    check(doc.get("s").text(buf) == "x\"y\\z\xc2\xb0\xf0\x9f\x98\x80\n", "string escapes and surrogate pair");
    check(doc.get("o").get("k").get("deep").isArray(), "nested lookups");
    check(doc.get("e").isString() && doc.get("e").text(buf).empty(), "empty string");
    check(doc.get("escA").number() == 7, "escaped key");
    check(!doc.get("missing").valid() && !doc.get("a").get("x").valid(), "missing members");
    char small[4];
    check(doc.get("s").text(small) == "x\"y", "text cut to fit");

    int members = 0;
    doc.forEachMember([&](const json::Value &k, const json::Value &) {
        ++members;
        check(k.isString(), "member keys are strings");
    });
    check(members == 6, "member count");

    for (const char *bad : {"", "{", "{\"a\":}", "[1,]", "{\"a\" 1}", "tru", "\"x", "01", "1.", "{} x",
                            "\"bad \\q escape\"", "\"raw \x01 control\""}) {
        check(!json::parse(bad).valid(), bad);
    }
    std::string deep(200, '[');
    deep.append(200, ']');
    check(!json::parse(deep).valid(), "nesting limit");

    std::string out;
    json::appendString(out, "a\"b\\c\x01");
    check(out == R"("a\"b\\c\u0001")", "appendString escapes");
}

// A server frame (unmasked): text, or ping with a payload.
static std::string serverFrame(uint8_t opcode, const std::string &payload, bool fin = true) {
    std::string f;
    f.push_back(static_cast<char>((fin ? 0x80 : 0) | opcode));
    if (payload.size() < 126) {
        f.push_back(static_cast<char>(payload.size()));
    } else {
        f.push_back(126);
        f.push_back(static_cast<char>(payload.size() >> 8));
        f.push_back(static_cast<char>(payload.size() & 0xFF));
    }
    return f + payload;
}

static void testWebSocket() {
    WebSocketFramer ws;
    ws.reserve(1024);
    std::string tx;
    ParsedUrl url = ParsedUrl::parse("http://ha.example:8124/api/websocket", true);
    const uint8_t rnd[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    ws.appendUpgradeRequest(tx, url, rnd);
    check(tx == "GET /api/websocket HTTP/1.1\r\nHost: ha.example:8124\r\nUpgrade: websocket\r\n"
                "Connection: Upgrade\r\nSec-WebSocket-Key: AQIDBAUGBwgJCgsMDQ4PEA==\r\n"
                "Sec-WebSocket-Version: 13\r\n\r\n",
          "upgrade request");

    std::vector<std::string> got;
    auto onText = [&](std::string_view m) { got.emplace_back(m); };
    std::string out;
    const std::string big(300, 'x');
    std::string wire = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n" + serverFrame(0x1, "hello") +
                       serverFrame(0x9, "pp") + serverFrame(0x1, "fr", false) + serverFrame(0x0, "ag") +
                       serverFrame(0x1, big);
    // Fed a byte at a time: frames split across reads.
    for (char c : wire) ws.feed(&c, 1, onText, out);
    check(ws.state() == WebSocketFramer::State::Open, "open after 101");
    check(got.size() == 3 && got[0] == "hello" && got[1] == "frag" && got[2] == big, "text messages");
    check(ws.largestMessage() == big.size(), "largest message");
    check(out.size() == 2 + 4 + 2 && static_cast<uint8_t>(out[0]) == 0x8A, "pong answers ping");

    std::string frame;
    const uint8_t mask[4] = {0xA, 0xB, 0xC, 0xD};
    ws.appendTextFrame(frame, "hi", mask);
    check(frame.size() == 8 && static_cast<uint8_t>(frame[1]) == (0x80 | 2) && (frame[6] ^ 0xA) == 'h', "masked text frame");

    WebSocketFramer refused;
    std::string rtx;
    const std::string resp = "HTTP/1.1 403 Forbidden\r\n\r\n";
    refused.feed(resp.data(), resp.size(), onText, rtx);
    check(refused.state() == WebSocketFramer::State::Error, "no 101: error");
}

int main() {
    testJson();
    testWebSocket();
    if (g_failures == 0) std::printf("json_ws: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
