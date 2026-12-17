// The in-place JSON reader (yad/json_view.hpp), the WebSocket framer and the HTTP response parser
// (yad/net_proto.hpp).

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

static int g_items = 0;
static void countItem(const json::Value &) { ++g_items; }

static void testJson() {
    const json::Value doc = json::parse(
        R"( {"a": 1.5e2, "b": [true, false, null, -0.25], "s": "x\"y\\z\u00b0\uD83D\ude00\n",)"
        R"( "o": {"k": {"deep": [[], {}]}}, "e": "", "esc\u0041": 7} )");
    check(doc.isObject(), "root is an object");
    check(doc.get("a").isNumber() && doc.get("a").number() == 150.0, "number with exponent");
    int items = 0;
    bool sawTrue = false;
    doc.get("b").forEachItem([&](const json::Value &v) {
        ++items;
        if (v.isTrue()) sawTrue = true;
    });
    check(items == 4 && sawTrue, "array items");
    doc.get("b").forEachItem(countItem);  // a plain function
    check(g_items == 4, "items to a plain function");
    FunctionRef<void(const json::Value &)> none = nullptr;
    check(!none, "null FunctionRef");
    FunctionRef<void(int)> dropsResult = [](int x) { return x * 2; };
    dropsResult(1);
    char buf[64];
    check(doc.get("s").text(buf) == "x\"y\\z\xc2\xb0\xf0\x9f\x98\x80\n", "string escapes and surrogate pair");
    check(doc.get("o").get("k").get("deep").isArray(), "nested lookups");
    check(doc.get("e").isString() && doc.get("e").text(buf).empty(), "empty string");
    check(doc.get("escA").number() == 7, "escaped key");
    check(!doc.get("esc").valid() && !doc.get("escAB").valid(), "escaped key: no prefix match");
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
    // A lone surrogate is U+FFFD (no invalid UTF-8); a high one before a non-surrogate too.
    check(json::parse(R"("a\udc00b")").text(buf) == "a\xef\xbf\xbd" "b", "lone low surrogate");
    check(json::parse(R"("\ud83dx")").text(buf) == "\xef\xbf\xbd" "x", "lone high surrogate");
    // equals() compares the whole text, however long, escaped or not.
    std::string longText = "\"\\n" + std::string(300, 'y') + "\"";
    const json::Value longVal = json::parse(longText);
    check(longVal.equals("\n" + std::string(300, 'y')), "long escaped string equals");
    check(!longVal.equals("\n" + std::string(254, 'y')), "no match on a prefix");
    check(json::parse(R"({"k": 1, "k": 2})").get("k").number() == 1, "first of duplicate keys");
    // A multibyte character is never cut in half.
    char three[3];
    check(json::parse(R"("\u20ac")").text(three).empty(), "no half character");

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

    WebSocketFramer huge;
    std::string htx;
    std::string hwire = "HTTP/1.1 101 Switching Protocols\r\n\r\n";
    hwire += static_cast<char>(0x81);
    hwire += static_cast<char>(127);
    for (int i = 0; i < 8; ++i) hwire += static_cast<char>(0xFF);  // a 2^64 - 1 byte message
    huge.feed(hwire.data(), hwire.size(), onText, htx);
    check(huge.state() == WebSocketFramer::State::Error, "oversized frame length: error");

    WebSocketFramer refused;
    std::string rtx;
    const std::string resp = "HTTP/1.1 403 Forbidden\r\n\r\n";
    refused.feed(resp.data(), resp.size(), onText, rtx);
    check(refused.state() == WebSocketFramer::State::Error, "no 101: error");
}

struct HttpRun {
    HttpResponseParser::State state;
    std::string body;
    bool keepAlive;
    int code;
};

// Feeds `wire` in pieces of `step` bytes.
static HttpRun runHttp(HttpResponseParser &p, const std::string &wire, size_t step, bool eof = false) {
    HttpRun r{};
    auto onBody = [&](const char *d, size_t n) { r.body.append(d, n); };
    p.reset();
    for (size_t i = 0; i < wire.size(); i += step) p.feed(wire.data() + i, std::min(step, wire.size() - i), onBody);
    if (eof) p.finishEof(onBody);
    r.state = p.state();
    r.keepAlive = p.canKeepAlive();
    r.code = p.statusCode();
    return r;
}

static void testHttp() {
    HttpResponseParser p;
    const std::string chunked =
        "HTTP/1.1 200 OK\r\nTransfer-ENCODING: Chunked\r\nContent-Type: text/plain\r\n\r\n"
        "5;ext=1\r\nhello\r\n7\r\n, world\r\n0\r\nX-Trailer: 1\r\n\r\n";
    for (size_t step : {size_t{1}, size_t{3}, size_t{4096}}) {
        const HttpRun r = runHttp(p, chunked, step);
        check(r.state == HttpResponseParser::State::Done && r.body == "hello, world" && r.keepAlive && r.code == 200,
              "chunked body, any split");
    }
    HttpRun r = runHttp(p, "\r\n\r\nHTTP/1.1 404 Not Found\r\ncontent-length: 3\r\n\r\nabcEXTRA", 2);
    check(r.state == HttpResponseParser::State::Done && r.body == "abc" && r.code == 404 && !r.keepAlive,
          "stray line ends, Content-Length, bytes past the end");
    r = runHttp(p, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: Close\r\n\r\nok", 5);
    check(r.state == HttpResponseParser::State::Done && r.body == "ok" && !r.keepAlive, "Connection: close");
    r = runHttp(p, "HTTP/1.0 200 OK\r\n\r\nuntil eof", 4, true);
    check(r.state == HttpResponseParser::State::Done && r.body == "until eof" && !r.keepAlive, "body until EOF");
    r = runHttp(p, "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort", 64, true);
    check(r.state == HttpResponseParser::State::Error, "short body is an error");
    check(runHttp(p, "HTTP/1.1 200 OK\r\n" + std::string(20000, 'x'), 512).state == HttpResponseParser::State::Error,
          "oversized headers are an error");

    // gzip of "hello, gzip" (mtime 0), chunked.
    const uint8_t gz[] = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xff, 0xcb, 0x48, 0xcd, 0xc9,
                          0xc9, 0xd7, 0x51, 0x48, 0xaf, 0xca, 0x2c, 0x00, 0x00, 0x4a, 0x9b, 0xb1, 0x5c, 0x0b,
                          0x00, 0x00, 0x00};
    char size[8];
    std::snprintf(size, sizeof(size), "%zx", sizeof(gz));
    const std::string gzWire = std::string("HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nTransfer-Encoding: chunked\r\n\r\n") +
                               size + "\r\n" + std::string(reinterpret_cast<const char *>(gz), sizeof(gz)) + "\r\n0\r\n\r\n";
    HttpResponseParser gp;
    gp.prepareGzip(1024);
    for (int i = 0; i < 2; ++i) {  // the inflater is reused
        r = runHttp(gp, gzWire, 7);
        check(r.state == HttpResponseParser::State::Done && r.body == "hello, gzip", "gzip body");
    }

    // Truncated gzip (the stream's end never comes): an error, not a short body.
    const std::string cut(reinterpret_cast<const char *>(gz), sizeof(gz) - 12);
    r = runHttp(gp, "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: " + std::to_string(cut.size()) +
                        "\r\n\r\n" + cut, 5);
    check(r.state == HttpResponseParser::State::Error, "truncated gzip is an error");
    r = runHttp(gp, gzWire, 4096);
    check(r.state == HttpResponseParser::State::Done && r.body == "hello, gzip", "gzip again after an error");

    for (const char *bad : {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\nab\r\n0\r\n\r\n",
                            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n\r\nab\r\n0\r\n\r\n",
                            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nabXY0\r\n\r\n",
                            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n10000000000000000\r\n",
                            "HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999999\r\n\r\n",
                            "HTTP/1.1 200 OK\r\nContent-Length: 12abc\r\n\r\n",
                            "HTTP/1.1 200 OK\r\nContent-Length:\r\n\r\n",
                            "HTTP/1.1 2000000000000 OK\r\nContent-Length: 0\r\n\r\n",
                            "garbage\r\n\r\n"}) {
        check(runHttp(p, bad, 3).state == HttpResponseParser::State::Error, bad);
    }
    r = runHttp(p, "HTTP/1.1 204\r\nContent-Length: 0 \r\n\r\n", 3);
    check(r.state == HttpResponseParser::State::Done && r.code == 204, "status without a reason, padded length");
    r = runHttp(p, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2 ; x=y\nab\n0\n\n", 1);
    check(r.state == HttpResponseParser::State::Done && r.body == "ab", "chunk extension, bare LF");

    std::string req;
    ParsedUrl url = ParsedUrl::parse("http://host.lan:9100/metrics?collect[]=cpu", false);
    appendHttpRequest(req, "GET", url, true, true);
    check(req == "GET /metrics?collect[]=cpu HTTP/1.1\r\nHost: host.lan:9100\r\nAccept-Encoding: gzip\r\n"
                 "Connection: keep-alive\r\nUser-Agent: yad/1.0\r\n\r\n",
          "GET request");
    req.clear();
    appendHttpRequest(req, "POST", ParsedUrl::parse("https://h/api", false), false, false, "X-Key: k\r\n", "{}",
                      "application/json");
    check(req == "POST /api HTTP/1.1\r\nHost: h\r\nConnection: close\r\nUser-Agent: yad/1.0\r\nX-Key: k\r\n"
                 "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}",
          "POST request");
}

int main() {
    testJson();
    testWebSocket();
    testHttp();
    if (g_failures == 0) std::printf("json_ws: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
