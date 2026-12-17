// Immich photo frame: picks a random asset (POST /api/search/random), downloads its preview JPEG
// and decodes it, fitted with black bars, to the whole screen. The next photo is fetched and
// decoded in the background so it can be swapped in exactly when the interval elapses.
//
// Everything the frame uses is reserved when it is created (at device startup): the download
// buffer, both images, the decoder's working memory, the request texts and the stream. Showing
// photos, and switching to the frame and back, allocates nothing.
#include "yad_immich/photo_frame.hpp"

#include "jpeg_decode.hpp"
#include "yad/assets.hpp"
#include "yad/fb.hpp"
#include "yad/json_view.hpp"
#include "yad/net_proto.hpp"
#include "yad/text_buf.hpp"
#include "yad_immich/image.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace yad::immich {

namespace {

// The download buffer: search replies and preview JPEGs, with room behind a JPEG to re-encode it in
// place (see jpegInPlaceCapacity). Immich previews (1440p) are 0.1-1 MB.
constexpr size_t kBodyBytes = 2u * 1024u * 1024u;
constexpr uint64_t kRequestTimeoutMs = 15000;
constexpr uint64_t kPrefetchLeadMs = 4000;  // start fetching this long before the swap is due
constexpr uint64_t kRetryMs = 5000;
constexpr int kSearchBatch = 24;      // random candidates per search (filtered by orientation)
constexpr int kFailsBeforeStatus = 3;  // keep "loading photo..." until this many failures in a row

struct ImmichConfig {
    std::string url;                       // e.g. "http://192.168.1.10:2283"
    std::string apiKey;                    // needs asset.read + asset.view
    std::string apiKeyEnv = "IMMICH_API_KEY";
    std::string apiKeyFile;
    int intervalMs = 10000;
    std::vector<std::string> albumIds;     // optional: pick only from these albums
    bool favoritesOnly = false;
    std::string orientation;               // "" (any), "landscape" or "portrait"
    std::string size = "preview";          // thumbnail size requested from Immich
    bool tlsVerify = true;
    // Status text look, from the dashboard theme.
    Color background = Color::rgba(0, 0, 0);
    Color muted = Color::rgba(0x7d, 0x8f, 0xa3);
    int fontSize = 14;
};

std::string jsonString(const json::Value &obj, const char *key, const std::string &fallback = {}) {
    const json::Value v = obj.get(key);
    if (!v.isString()) return fallback;
    char buf[512];
    return std::string(v.text(buf));
}

int jsonInt(const json::Value &obj, const char *key, int fallback) {
    const json::Value v = obj.get(key);
    return v.isNumber() ? static_cast<int>(v.number()) : fallback;
}

bool jsonBool(const json::Value &obj, const char *key, bool fallback) {
    const json::Value v = obj.get(key);
    return v.isBool() ? v.isTrue() : fallback;
}

ImmichConfig parseConfig(std::string_view settingsJson) {
    ImmichConfig ic;
    const json::Value root = json::parse(settingsJson);
    if (!root.isObject()) return ic;
    if (const json::Value theme = root.get("theme"); theme.isObject()) {
        ic.muted = Color::fromHex(jsonString(theme, "muted"), ic.muted);
        ic.fontSize = jsonInt(theme, "font_size", ic.fontSize);
    }
    const json::Value im = root.get("immich");
    if (im.isObject()) {
        ic.url = jsonString(im, "url");
        ic.apiKey = jsonString(im, "api_key");
        ic.apiKeyEnv = jsonString(im, "api_key_env", ic.apiKeyEnv);
        ic.apiKeyFile = jsonString(im, "api_key_file");
        ic.intervalMs = std::max(2000, jsonInt(im, "interval_ms", ic.intervalMs));
        ic.favoritesOnly = jsonBool(im, "favorites_only", false);
        ic.size = jsonString(im, "size", ic.size);
        std::string o = jsonString(im, "orientation");
        for (char &ch : o) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (o == "landscape" || o == "wide" || o == "horizontal") ic.orientation = "landscape";
        else if (o == "portrait" || o == "tall" || o == "vertical") ic.orientation = "portrait";
        ic.tlsVerify = jsonBool(im, "tls_verify", true);
        im.get("album_ids").forEachItem([&](const json::Value &a) {
            char buf[128];
            if (a.isString() && !a.text(buf).empty()) ic.albumIds.emplace_back(buf);
        });
    }
    return ic;
}

std::string trimWs(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) ++a;
    return s.substr(a);
}

class PhotoFrame final : public IScreenApp {
public:
    PhotoFrame(IPlatform &platform, Framebuffer &fb, ImmichConfig cfg)
        : platform_(platform), cfg_(std::move(cfg)), fb_(fb) {
        setup();
    }
    ~PhotoFrame() override {
        if (stream_) stream_->close();
        delete[] body_;
    }

    int width() const override { return fb_.width(); }
    int height() const override { return fb_.height(); }
    int stripHeight() const override { return fb_.bufferHeight(); }

    void enter(uint64_t nowMs) override;
    void leave() override;
    void beginFrame(uint64_t nowMs, std::time_t, bool) override;
    const Framebuffer &renderStrip(int y, int lineCount) override;
    void step(uint64_t nowMs) override;
    bool hasActiveWork() const override { return phase_ != Phase::Idle; }
    bool onTap(int, int) override { return true; }  // any tap goes back to the dashboard
    void diagnostics(DiagText &out) const override;

private:
    enum class Phase { Idle, Search, Fetch };
    using Text = TextBuf<80>;

    void setup();
    void startRequest(uint64_t nowMs, bool search, std::string_view assetId = {});
    void failed(uint64_t nowMs, const char *err);
    void onResponse(uint64_t nowMs);
    void readCandidates();
    void decodeQueued();

    IPlatform &platform_;
    ImmichConfig cfg_;
    Framebuffer &fb_;  // the dashboard's, lent while the frame is on screen
    bool enabled_ = false;
    Text status_;  // shown while there is no photo; empty = "loading photo..."

    Phase phase_ = Phase::Idle;
    ParsedUrl base_;
    ParsedUrl reqUrl_;  // base_ with the request's path
    std::string apiKeyHeader_;
    std::string searchBody_;  // the search request's JSON, the same every time
    std::unique_ptr<ITcpTlsStream> stream_;
    HttpResponseParser http_;
    std::string tx_;
    size_t txSent_ = 0;
    uint8_t *body_ = nullptr;  // kBodyBytes
    size_t bodyLen_ = 0;
    bool bodyOverflow_ = false;
    uint64_t startMs_ = 0;
    uint64_t deadlineMs_ = 0;
    uint64_t nextAttemptMs_ = 0;
    uint64_t shownAtMs_ = 0;
    JpegDecoder decoder_;
    Image565 shown_;
    Image565 pending_;
    bool hasPending_ = false;
    bool decodeQueued_ = false;  // downloaded JPEG in body_, decoded at the next frame start
    // Asset ids from the last random search, already filtered; taken from the back.
    TextBuf<40> candidates_[kSearchBatch];
    int candidateCount_ = 0;
    int consecutiveFails_ = 0;

    // Diagnostics
    uint64_t okCount_ = 0;
    uint64_t failCount_ = 0;
    size_t lastBytes_ = 0;
    uint32_t lastFetchMs_ = 0;  // search + download
    uint32_t lastDecodeMs_ = 0;
    int srcW_ = 0, srcH_ = 0, outW_ = 0, outH_ = 0;
    Text lastError_;
};

void PhotoFrame::setup() {
    std::string key = trimWs(cfg_.apiKey);
    if (key.empty() && !cfg_.apiKeyEnv.empty()) key = trimWs(platform_.resolveEnv(cfg_.apiKeyEnv));
    if (key.empty() && !cfg_.apiKeyFile.empty()) {
        std::string path = cfg_.apiKeyFile;
        if (path.size() >= 2 && path[0] == '~' && path[1] == '/') {
            const std::string home = platform_.resolveEnv("HOME");
            if (!home.empty()) path = home + path.substr(1);
        }
        key = trimWs(platform_.readFileText(path));
    }
    if (cfg_.url.empty()) {
        status_ = "immich: no url";
        return;
    }
    std::string base = cfg_.url;
    while (!base.empty() && base.back() == '/') base.pop_back();
    base_ = ParsedUrl::parse(base, false);
    if (!base_.valid) {
        status_ = "immich: invalid url";
        return;
    }
    if (base_.path == "/") base_.path.clear();
    if (key.empty()) {
        status_ = "immich: no api key";
        return;
    }
    apiKeyHeader_ = "x-api-key: " + key + "\r\n";

    // The search request's body never changes.
    searchBody_ = "{\"size\":" + std::to_string(kSearchBatch) + ",\"type\":\"IMAGE\"";
    if (cfg_.favoritesOnly) searchBody_ += ",\"isFavorite\":true";
    if (!cfg_.albumIds.empty()) {
        searchBody_ += ",\"albumIds\":[";
        for (size_t i = 0; i < cfg_.albumIds.size(); ++i) {
            if (i) searchBody_ += ',';
            json::appendString(searchBody_, cfg_.albumIds[i]);
        }
        searchBody_ += ']';
    }
    searchBody_ += '}';

    // Everything a photo needs, reserved now.
    const int w = fb_.width();
    const int h = fb_.height();
    reqUrl_ = base_;
    reqUrl_.path.reserve(base_.path.size() + 128 + cfg_.size.size());
    tx_.reserve(1024 + apiKeyHeader_.size() + searchBody_.size() + base_.host.size() + reqUrl_.path.capacity());
    http_.reserveHeaders(2048);
    body_ = new (std::nothrow) uint8_t[kBodyBytes];
    stream_ = platform_.createStream();
    const size_t pixels = static_cast<size_t>(w) * static_cast<size_t>(h);
    if (!body_ || !stream_ || !shown_.reserve(pixels) || !pending_.reserve(pixels) || !decoder_.prepare(w)) {
        delete[] body_;
        body_ = nullptr;
        stream_.reset();
        shown_.release();
        pending_.release();
        status_ = "immich: not enough memory";
        return;
    }
    enabled_ = true;
}

void PhotoFrame::enter(uint64_t nowMs) {
    // A fresh start each time: "loading photo..." until the first photo is in.
    shown_.clear();
    pending_.clear();
    hasPending_ = false;
    decodeQueued_ = false;
    shownAtMs_ = 0;
    nextAttemptMs_ = nowMs;
    consecutiveFails_ = 0;
    if (enabled_) status_.clear();
}

void PhotoFrame::leave() {
    if (stream_) stream_->close();
    phase_ = Phase::Idle;
}

// Called at the start of every frame, before anything is drawn: the only place the shown photo
// changes, so a frame never mixes two photos, and the only place the (slow) decode runs.
void PhotoFrame::beginFrame(uint64_t nowMs, std::time_t, bool) {
    if (!enabled_) return;
    decodeQueued();
    const uint64_t interval = static_cast<uint64_t>(cfg_.intervalMs);
    if (hasPending_ && (shown_.empty() || shownAtMs_ == 0 || nowMs >= shownAtMs_ + interval)) {
        swap(shown_, pending_);
        pending_.clear();
        hasPending_ = false;
        shownAtMs_ = nowMs;
        status_.clear();
    }
}

const Framebuffer &PhotoFrame::renderStrip(int y, int lineCount) {
    fb_.setStripWindow(y, lineCount);
    if (fb_.stripHeight() <= 0) return fb_;
    fb_.clear(cfg_.background);
    const int screenW = fb_.width();
    const int screenH = fb_.height();
    if (!shown_.empty()) {
        const int w = std::min(shown_.width, screenW);
        const int h = std::min(shown_.height, screenH);
        fb_.blit565((screenW - w) / 2, (screenH - h) / 2, w, h, shown_.data(), shown_.width);
    } else if (const BitmapFont *f = findBitmapFont(cfg_.fontSize, false)) {
        fb_.drawText({0, 0, screenW, screenH}, *f, status_.empty() ? "loading photo..." : status_.c_str(), cfg_.muted,
                     AlignCenter);
    }
    return fb_;
}

void PhotoFrame::startRequest(uint64_t nowMs, bool search, std::string_view assetId) {
    // Paths and request texts fit the capacity reserved in setup(): no allocation.
    reqUrl_.path.assign(base_.path);
    tx_.clear();
    txSent_ = 0;
    if (search) {
        reqUrl_.path.append("/api/search/random");
        appendHttpRequest(tx_, "POST", reqUrl_, false, false, apiKeyHeader_, searchBody_, "application/json");
        phase_ = Phase::Search;
        startMs_ = nowMs;
    } else {
        reqUrl_.path.append("/api/assets/").append(assetId).append("/thumbnail?size=").append(cfg_.size);
        appendHttpRequest(tx_, "GET", reqUrl_, false, false, apiKeyHeader_);
        phase_ = Phase::Fetch;
    }
    http_.reset();
    bodyLen_ = 0;
    bodyOverflow_ = false;
    deadlineMs_ = nowMs + kRequestTimeoutMs;
    stream_->close();
    if (!stream_->beginConnect(reqUrl_.host, reqUrl_.port, reqUrl_.isTls, cfg_.tlsVerify)) {
        failed(nowMs, stream_->lastError());
    }
}

void PhotoFrame::failed(uint64_t nowMs, const char *err) {
    stream_->close();
    phase_ = Phase::Idle;
    nextAttemptMs_ = nowMs + kRetryMs;
    ++failCount_;
    ++consecutiveFails_;
    lastError_ = err;
    if (shown_.empty() && consecutiveFails_ >= kFailsBeforeStatus) status_.format("immich: %s", err);
}

// The search reply (an array of assets, read in place in body_) -> candidates_.
void PhotoFrame::readCandidates() {
    const std::string &want = cfg_.orientation;
    candidateCount_ = 0;
    const json::Value doc = json::parse(std::string_view(reinterpret_cast<const char *>(body_), bodyLen_));
    doc.forEachItem([&](const json::Value &a) {
        if (candidateCount_ >= kSearchBatch) return;
        const json::Value jid = a.get("id");
        char id[48];
        // Ids are UUIDs: anything longer, or that would change the request path, is skipped.
        if (!jid.isString() || jid.raw().size() > sizeof(id) - 1) return;
        const std::string_view v = jid.text(id);
        if (v.empty() || v.size() >= sizeof(candidates_[0].s) || v.find_first_of("/?#& ") != std::string_view::npos) {
            return;
        }
        const json::Value jw = a.get("width");
        const json::Value jh = a.get("height");
        if (!want.empty() && jw.isNumber() && jh.isNumber() && jw.number() > 0 && jh.number() > 0) {
            const bool wide = jw.number() > jh.number();
            const bool tall = jh.number() > jw.number();
            if ((want == "landscape" && !wide) || (want == "portrait" && !tall)) return;
        }
        candidates_[candidateCount_++] = v;
    });
}

void PhotoFrame::onResponse(uint64_t nowMs) {
    const int code = http_.statusCode();
    stream_->close();
    if (http_.state() != HttpResponseParser::State::Done || code < 200 || code >= 300) {
        Text err;
        if (code > 0) err.format("http %d", code);
        else err = "bad response";
        failed(nowMs, err.c_str());
        return;
    }
    if (bodyOverflow_) {
        failed(nowMs, "photo too large");
        return;
    }

    if (phase_ == Phase::Search) {
        readCandidates();
        if (candidateCount_ == 0) {
            Text err;
            if (cfg_.orientation.empty()) err = "no photo found";
            else err.format("no %s photo found", cfg_.orientation.c_str());
            failed(nowMs, err.c_str());
            return;
        }
        const TextBuf<40> &id = candidates_[--candidateCount_];
        startRequest(nowMs, false, id.view());
        return;
    }

    // Fetch done: check, then decode at the next frame start.
    phase_ = Phase::Idle;
    lastBytes_ = bodyLen_;
    lastFetchMs_ = static_cast<uint32_t>(nowMs - startMs_);
    int srcW = 0, srcH = 0;
    if (!jpegDimensions(body_, bodyLen_, srcW, srcH)) {
        failed(nowMs, "not a JPEG");
        return;
    }
    // Immich's width/height can disagree with the rendered preview (e.g. odd EXIF orientation):
    // re-check the real shape and quietly move on to the next candidate.
    const std::string &want = cfg_.orientation;
    if ((want == "landscape" && srcW <= srcH) || (want == "portrait" && srcH <= srcW)) {
        bodyLen_ = 0;
        nextAttemptMs_ = nowMs;
        return;
    }
    // Decoding blocks for up to ~1 s on an MCU. Devices call step() between display strips, so doing
    // it here could freeze a half-sent frame; defer to the start of the next frame (beginFrame).
    decodeQueued_ = true;
}

void PhotoFrame::decodeQueued() {
    if (!decodeQueued_) return;
    decodeQueued_ = false;
    const int boxW = fb_.width();
    const int boxH = fb_.height();
    int srcW = 0, srcH = 0;
    if (!jpegDimensions(body_, bodyLen_, srcW, srcH)) {
        bodyLen_ = 0;
        failed(platform_.nowMs(), "not a JPEG");
        return;
    }
    int outW = 0, outH = 0;
    // Never upscale; multiples of 8 keep hardware/SIMD decoders' scalers happy.
    fitContain(srcW, srcH, std::min(boxW, srcW), std::min(boxH, srcH), 8, outW, outH);
    const uint64_t t0 = platform_.nowMs();
    TextBuf<64> err;
    // The decoder uses the rest of the download buffer as scratch (in-place transcode).
    const bool ok = decoder_.decode(body_, bodyLen_, kBodyBytes, outW, outH, pending_, err);
    const uint64_t t1 = platform_.nowMs();
    bodyLen_ = 0;
    lastDecodeMs_ = static_cast<uint32_t>(t1 - t0);
    srcW_ = srcW;
    srcH_ = srcH;
    outW_ = outW;
    outH_ = outH;
    if (!ok || pending_.empty()) {
        pending_.clear();
        Text msg;
        msg.format("decode: %s", err.empty() ? "failed" : err.c_str());
        failed(t1, msg.c_str());
        return;
    }
    ++okCount_;
    consecutiveFails_ = 0;
    lastError_.clear();
    hasPending_ = true;
}

void PhotoFrame::step(uint64_t nowMs) {
    if (!enabled_) return;
    const uint64_t interval = static_cast<uint64_t>(cfg_.intervalMs);

    if (phase_ == Phase::Idle) {
        const bool due = shown_.empty() || shownAtMs_ == 0 || nowMs + kPrefetchLeadMs >= shownAtMs_ + interval;
        if (!hasPending_ && !decodeQueued_ && due && nowMs >= nextAttemptMs_) {
            if (candidateCount_ > 0) {
                const TextBuf<40> &id = candidates_[--candidateCount_];
                startMs_ = nowMs;
                startRequest(nowMs, false, id.view());
            } else {
                startRequest(nowMs, true);
            }
        }
        return;
    }

    if (nowMs >= deadlineMs_) {
        failed(nowMs, "timeout");
        return;
    }
    const auto st = stream_->pollConnect();
    if (st == ITcpTlsStream::State::Error || st == ITcpTlsStream::State::Idle) {
        failed(nowMs, stream_->lastError()[0] ? stream_->lastError() : "connect failed");
        return;
    }
    if (st != ITcpTlsStream::State::Open) return;

    if (txSent_ < tx_.size()) {
        const int nw = stream_->write(reinterpret_cast<const uint8_t *>(tx_.data()) + txSent_, tx_.size() - txSent_);
        if (nw < 0) {
            failed(nowMs, "write failed");
            return;
        }
        txSent_ += static_cast<size_t>(nw);
        if (txSent_ < tx_.size()) return;
    }

    auto onBody = [this](const char *chunk, size_t len) {
        if (bodyOverflow_) return;
        if (len > kBodyBytes - bodyLen_) {
            bodyOverflow_ = true;
            return;
        }
        std::memcpy(body_ + bodyLen_, chunk, len);
        bodyLen_ += len;
    };
    char buf[4096];
    for (int iter = 0; iter < 32; ++iter) {
        const int nr = stream_->read(reinterpret_cast<uint8_t *>(buf), sizeof(buf));
        if (nr > 0) {
            const auto hs = http_.feed(buf, static_cast<size_t>(nr), onBody);
            if (hs == HttpResponseParser::State::Done || hs == HttpResponseParser::State::Error) {
                onResponse(platform_.nowMs());
                return;
            }
        } else if (nr < 0) {
            http_.finishEof(onBody);
            onResponse(platform_.nowMs());
            return;
        } else {
            return;
        }
    }
}

void PhotoFrame::diagnostics(DiagText &out) const {
    out.format("ok=%llu fail=%llu %dx%d->%dx%d %uB fetch=%u decode=%u ms spills=%u%s%s",
               static_cast<unsigned long long>(okCount_), static_cast<unsigned long long>(failCount_), srcW_, srcH_,
               outW_, outH_, static_cast<unsigned>(lastBytes_), static_cast<unsigned>(lastFetchMs_),
               static_cast<unsigned>(lastDecodeMs_), JpegDecoder::spills(), lastError_.empty() ? "" : " err=",
               lastError_.c_str());
}

}  // namespace

std::unique_ptr<IScreenApp> createPhotoFrame(IPlatform &platform, Framebuffer &fb, std::string_view settingsJson) {
    return std::make_unique<PhotoFrame>(platform, fb, parseConfig(settingsJson));
}

}  // namespace yad::immich
