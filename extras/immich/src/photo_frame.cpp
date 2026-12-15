// Immich photo frame: picks a random asset (POST /api/search/random), downloads its preview JPEG
// and decodes it, fitted with black bars, to the whole screen. The next photo is fetched and
// decoded in the background so it can be swapped in exactly when the interval elapses.
#include "yad_immich/photo_frame.hpp"

#include "jpeg_decode.hpp"
#include "yad/assets.hpp"
#include "yad/fb.hpp"
#include "yad/net_proto.hpp"
#include "yad_immich/image.hpp"

#if __has_include(<cjson/cJSON.h>)
#include <cjson/cJSON.h>
#else
#include <cJSON.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

namespace yad::immich {

namespace {

constexpr size_t kMaxPhotoBytes = 6u * 1024u * 1024u;  // sanity cap on a downloaded preview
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

std::string jsonString(const cJSON *obj, const char *key, const std::string &fallback = {}) {
    const cJSON *v = obj ? cJSON_GetObjectItemCaseSensitive(obj, key) : nullptr;
    return (cJSON_IsString(v) && v->valuestring) ? std::string(v->valuestring) : fallback;
}

int jsonInt(const cJSON *obj, const char *key, int fallback) {
    const cJSON *v = obj ? cJSON_GetObjectItemCaseSensitive(obj, key) : nullptr;
    return cJSON_IsNumber(v) ? static_cast<int>(v->valuedouble) : fallback;
}

bool jsonBool(const cJSON *obj, const char *key, bool fallback) {
    const cJSON *v = obj ? cJSON_GetObjectItemCaseSensitive(obj, key) : nullptr;
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : fallback;
}

ImmichConfig parseConfig(std::string_view settingsJson) {
    ImmichConfig ic;
    cJSON *root = cJSON_ParseWithLength(settingsJson.data(), settingsJson.size());
    if (!root) return ic;
    if (const cJSON *theme = cJSON_GetObjectItemCaseSensitive(root, "theme"); cJSON_IsObject(theme)) {
        ic.muted = Color::fromHex(jsonString(theme, "muted"), ic.muted);
        ic.fontSize = jsonInt(theme, "font_size", ic.fontSize);
    }
    const cJSON *im = cJSON_GetObjectItemCaseSensitive(root, "immich");
    if (cJSON_IsObject(im)) {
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
        const cJSON *albums = cJSON_GetObjectItemCaseSensitive(im, "album_ids");
        if (cJSON_IsArray(albums)) {
            for (const cJSON *a = albums->child; a; a = a->next) {
                if (cJSON_IsString(a) && a->valuestring && a->valuestring[0]) ic.albumIds.emplace_back(a->valuestring);
            }
        }
    }
    cJSON_Delete(root);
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
    PhotoFrame(IPlatform &platform, int width, int height, int stripLines, ImmichConfig cfg)
        : platform_(platform), cfg_(std::move(cfg)), fb_(width, height, PixelFormat::RGB565, stripLines) {
        setup();
    }
    ~PhotoFrame() override {
        if (stream_) stream_->close();
    }

    int width() const override { return fb_.width(); }
    int height() const override { return fb_.height(); }
    int stripHeight() const override { return fb_.bufferHeight(); }

    void beginFrame(uint64_t nowMs, std::time_t, bool) override;
    const Framebuffer &renderStrip(int y, int lineCount) override;
    void step(uint64_t nowMs) override;
    bool hasActiveWork() const override { return phase_ != Phase::Idle; }
    bool onTap(int, int) override { return true; }  // any tap goes back to the dashboard
    std::string diagnostics() const override;

private:
    enum class Phase { Idle, Search, Fetch };

    void setup();
    void startRequest(uint64_t nowMs, bool search, const std::string &assetId = {});
    void failed(uint64_t nowMs, const std::string &err);
    void onResponse(uint64_t nowMs);
    void decodeQueued();

    IPlatform &platform_;
    ImmichConfig cfg_;
    Framebuffer fb_;
    bool enabled_ = false;
    std::string status_ = "loading photo...";

    Phase phase_ = Phase::Idle;
    ParsedUrl base_;
    std::string apiKeyHeader_;
    std::unique_ptr<ITcpTlsStream> stream_;
    HttpResponseParser http_;
    ParsedUrl reqUrl_;
    std::string tx_;
    std::string body_;
    bool bodyOverflow_ = false;
    bool bodyNoMem_ = false;               // heap had no block for the next body growth
    uint64_t startMs_ = 0;
    uint64_t deadlineMs_ = 0;
    uint64_t nextAttemptMs_ = 0;
    uint64_t shownAtMs_ = 0;
    Image565 shown_;
    Image565 pending_;
    bool hasPending_ = false;
    bool decodeQueued_ = false;            // downloaded JPEG in body_, decoded at the next frame start
    std::vector<std::string> candidates_;  // asset ids from the last random search, already filtered
    int consecutiveFails_ = 0;

    // Diagnostics
    uint64_t okCount_ = 0;
    uint64_t failCount_ = 0;
    size_t lastBytes_ = 0;
    uint32_t lastFetchMs_ = 0;  // search + download
    uint32_t lastDecodeMs_ = 0;
    int srcW_ = 0, srcH_ = 0, outW_ = 0, outH_ = 0;
    std::string lastError_;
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
    enabled_ = true;
    nextAttemptMs_ = 0;  // fetch the first photo right away
}

// Called at the start of every frame, before anything is drawn: the only place the shown photo
// changes, so a frame never mixes two photos, and the only place the (slow) decode runs.
void PhotoFrame::beginFrame(uint64_t nowMs, std::time_t, bool) {
    if (!enabled_) return;
    decodeQueued();
    const uint64_t interval = static_cast<uint64_t>(cfg_.intervalMs);
    if (hasPending_ && (shown_.empty() || shownAtMs_ == 0 || nowMs >= shownAtMs_ + interval)) {
        shown_ = std::move(pending_);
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
        fb_.blit565((screenW - w) / 2, (screenH - h) / 2, w, h, shown_.px.data(), shown_.width);
    } else if (const BitmapFont *f = findBitmapFont(cfg_.fontSize, false)) {
        fb_.drawText({0, 0, screenW, screenH}, *f, status_.empty() ? "loading photo..." : status_, cfg_.muted,
                     AlignCenter);
    }
    return fb_;
}

void PhotoFrame::startRequest(uint64_t nowMs, bool search, const std::string &assetId) {
    reqUrl_ = base_;
    std::string body;
    if (search) {
        reqUrl_.path = base_.path + "/api/search/random";
        cJSON *req = cJSON_CreateObject();
        cJSON_AddNumberToObject(req, "size", kSearchBatch);
        cJSON_AddStringToObject(req, "type", "IMAGE");
        if (cfg_.favoritesOnly) cJSON_AddBoolToObject(req, "isFavorite", true);
        if (!cfg_.albumIds.empty()) {
            cJSON *arr = cJSON_AddArrayToObject(req, "albumIds");
            for (const auto &a : cfg_.albumIds) cJSON_AddItemToArray(arr, cJSON_CreateString(a.c_str()));
        }
        if (char *txt = cJSON_PrintUnformatted(req)) {
            body = txt;
            cJSON_free(txt);
        }
        cJSON_Delete(req);
        phase_ = Phase::Search;
        startMs_ = nowMs;
    } else {
        reqUrl_.path = base_.path + "/api/assets/" + assetId + "/thumbnail?size=" + cfg_.size;
        phase_ = Phase::Fetch;
    }
    tx_ = buildHttpRequest(search ? "POST" : "GET", reqUrl_, false, false, apiKeyHeader_, body,
                           search ? "application/json" : nullptr);
    http_.reset();
    body_.clear();
    bodyOverflow_ = false;
    bodyNoMem_ = false;
    deadlineMs_ = nowMs + kRequestTimeoutMs;
    stream_ = platform_.createStream();
    if (!stream_ || !stream_->beginConnect(reqUrl_.host, reqUrl_.port, reqUrl_.isTls, cfg_.tlsVerify)) {
        failed(nowMs, stream_ ? stream_->lastError() : "stream alloc");
    }
}

void PhotoFrame::failed(uint64_t nowMs, const std::string &err) {
    if (stream_) {
        stream_->close();
        stream_.reset();
    }
    phase_ = Phase::Idle;
    nextAttemptMs_ = nowMs + kRetryMs;
    ++failCount_;
    ++consecutiveFails_;
    lastError_ = err;
    if (shown_.empty() && consecutiveFails_ >= kFailsBeforeStatus) status_ = "immich: " + err;
}

void PhotoFrame::onResponse(uint64_t nowMs) {
    const int code = http_.statusCode();
    if (stream_) {
        stream_->close();
        stream_.reset();
    }
    if (http_.state() != HttpResponseParser::State::Done || code < 200 || code >= 300) {
        failed(nowMs, code > 0 ? ("http " + std::to_string(code)) : std::string("bad response"));
        return;
    }
    if (bodyOverflow_) {
        failed(nowMs, "photo too large");
        return;
    }
    if (bodyNoMem_) {
        body_.clear();
        failed(nowMs, "no memory for download");
        return;
    }

    if (phase_ == Phase::Search) {
        const std::string &want = cfg_.orientation;
        candidates_.clear();
        if (cJSON *doc = cJSON_ParseWithLength(body_.data(), body_.size())) {
            const cJSON *a = nullptr;
            cJSON_ArrayForEach(a, doc) {
                const cJSON *jid = cJSON_GetObjectItemCaseSensitive(a, "id");
                if (!cJSON_IsString(jid) || !jid->valuestring) continue;
                const std::string id = jid->valuestring;
                if (id.empty() || id.find_first_of("/?#& ") != std::string::npos) continue;
                const cJSON *jw = cJSON_GetObjectItemCaseSensitive(a, "width");
                const cJSON *jh = cJSON_GetObjectItemCaseSensitive(a, "height");
                if (!want.empty() && cJSON_IsNumber(jw) && cJSON_IsNumber(jh) && jw->valuedouble > 0 &&
                    jh->valuedouble > 0) {
                    const bool wide = jw->valuedouble > jh->valuedouble;
                    const bool tall = jh->valuedouble > jw->valuedouble;
                    if ((want == "landscape" && !wide) || (want == "portrait" && !tall)) continue;
                }
                candidates_.push_back(id);
            }
            cJSON_Delete(doc);
        }
        if (candidates_.empty()) {
            failed(nowMs, want.empty() ? "no photo found" : ("no " + want + " photo found"));
            return;
        }
        const std::string id = candidates_.back();
        candidates_.pop_back();
        startRequest(nowMs, false, id);
        return;
    }

    // Fetch done: check, then decode at the next frame start.
    phase_ = Phase::Idle;
    lastBytes_ = body_.size();
    lastFetchMs_ = static_cast<uint32_t>(nowMs - startMs_);
    int srcW = 0, srcH = 0;
    if (!jpegDimensions(reinterpret_cast<const uint8_t *>(body_.data()), body_.size(), srcW, srcH)) {
        failed(nowMs, "not a JPEG");
        return;
    }
    // Immich's width/height can disagree with the rendered preview (e.g. odd EXIF orientation):
    // re-check the real shape and quietly move on to the next candidate.
    const std::string &want = cfg_.orientation;
    if ((want == "landscape" && srcW <= srcH) || (want == "portrait" && srcH <= srcW)) {
        body_.clear();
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
    if (!jpegDimensions(reinterpret_cast<const uint8_t *>(body_.data()), body_.size(), srcW, srcH)) {
        body_.clear();
        failed(platform_.nowMs(), "not a JPEG");
        return;
    }
    int outW = 0, outH = 0;
    // Never upscale; multiples of 8 keep hardware/SIMD decoders' scalers happy.
    fitContain(srcW, srcH, std::min(boxW, srcW), std::min(boxH, srcH), 8, outW, outH);
    const uint64_t t0 = platform_.nowMs();
    std::string err;
    Image565 img;
    // The decoder may use the buffer's spare capacity as scratch (in-place transcode); resizing
    // within capacity doesn't reallocate.
    const size_t jpegLen = body_.size();
    body_.resize(body_.capacity());
    const bool ok = decodeJpeg(reinterpret_cast<uint8_t *>(&body_[0]), jpegLen, body_.size(), outW, outH, img, err);
    const uint64_t t1 = platform_.nowMs();
    // Keep the download buffer's capacity for the next photo: reallocating a different-sized
    // multi-MB block every photo fragments PSRAM until large previews no longer fit.
    body_.clear();
    lastDecodeMs_ = static_cast<uint32_t>(t1 - t0);
    srcW_ = srcW;
    srcH_ = srcH;
    outW_ = outW;
    outH_ = outH;
    if (!ok || img.empty()) {
        failed(t1, "decode: " + (err.empty() ? std::string("failed") : err));
        return;
    }
    ++okCount_;
    consecutiveFails_ = 0;
    lastError_.clear();
    pending_ = std::move(img);
    hasPending_ = true;
}

void PhotoFrame::step(uint64_t nowMs) {
    if (!enabled_) return;
    const uint64_t interval = static_cast<uint64_t>(cfg_.intervalMs);

    if (phase_ == Phase::Idle) {
        const bool due = shown_.empty() || shownAtMs_ == 0 || nowMs + kPrefetchLeadMs >= shownAtMs_ + interval;
        if (!hasPending_ && !decodeQueued_ && due && nowMs >= nextAttemptMs_) {
            if (!candidates_.empty()) {
                const std::string id = candidates_.back();
                candidates_.pop_back();
                startMs_ = nowMs;
                startRequest(nowMs, false, id);
            } else {
                startRequest(nowMs, true);
            }
        }
        return;
    }
    if (!stream_) return;

    if (nowMs >= deadlineMs_) {
        failed(nowMs, "timeout");
        return;
    }
    const auto st = stream_->pollConnect();
    if (st == ITcpTlsStream::State::Error || st == ITcpTlsStream::State::Idle) {
        failed(nowMs, stream_->lastError().empty() ? "connect failed" : stream_->lastError());
        return;
    }
    if (st != ITcpTlsStream::State::Open) return;

    if (!tx_.empty()) {
        const int nw = stream_->write(reinterpret_cast<const uint8_t *>(tx_.data()), tx_.size());
        if (nw < 0) {
            failed(nowMs, "write failed");
            return;
        }
        tx_.erase(0, static_cast<size_t>(nw));
        if (!tx_.empty()) return;
    }

    auto onBody = [this](const char *chunk, size_t len) {
        if (body_.size() + len > kMaxPhotoBytes) {
            bodyOverflow_ = true;
            return;
        }
        if (bodyNoMem_) return;
        // One buffer per photo download, kept between photos and only grown: sized up front from
        // Content-Length with room for the decoder's in-place baseline transcode, so decoding needs
        // no second multi-MB block. Growth only goes into a block the heap actually has (a failed
        // operator new aborts on targets built without exceptions).
        const size_t needed = body_.size() + len;
        size_t want = 0;
        if (body_.empty()) {
            const size_t cl = http_.contentLength();
            if (cl > 0) want = jpegInPlaceCapacity(std::min(cl, kMaxPhotoBytes));
        }
        if (needed > body_.capacity()) want = std::max(want, std::max(needed, body_.capacity() * 2));
        if (want > body_.capacity()) {
            // Nothing to keep yet: drop the old block first so the heap needn't hold both.
            if (body_.empty()) std::string().swap(body_);
            if (platform_.largestFreeBlock() < want + 64 * 1024) {
                bodyNoMem_ = true;
                return;
            }
            body_.reserve(want);
        }
        body_.append(chunk, len);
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

std::string PhotoFrame::diagnostics() const {
    char line[192];
    std::snprintf(line, sizeof(line), "ok=%llu fail=%llu %dx%d->%dx%d %uB fetch=%u decode=%u ms%s%s",
                  static_cast<unsigned long long>(okCount_), static_cast<unsigned long long>(failCount_), srcW_,
                  srcH_, outW_, outH_, static_cast<unsigned>(lastBytes_), static_cast<unsigned>(lastFetchMs_),
                  static_cast<unsigned>(lastDecodeMs_), lastError_.empty() ? "" : " err=", lastError_.c_str());
    return line;
}

}  // namespace

std::unique_ptr<IScreenApp> createPhotoFrame(IPlatform &platform, int width, int height, int stripLines,
                                             std::string_view settingsJson) {
    return std::make_unique<PhotoFrame>(platform, width, height, stripLines, parseConfig(settingsJson));
}

}  // namespace yad::immich
