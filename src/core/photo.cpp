// Immich photo frame: picks a random asset (POST /api/search/random), downloads its preview JPEG
// and decodes it, fitted with black bars, into the "photo" card. The next photo is fetched and
// decoded in the background so it can be swapped in exactly when the interval elapses.
#include "yad/engine.hpp"

#if __has_include(<cjson/cJSON.h>)
#include <cjson/cJSON.h>
#else
#include <cJSON.h>
#endif

#include <algorithm>

namespace yad {

namespace {
constexpr size_t kMaxPhotoBytes = 6u * 1024u * 1024u;  // sanity cap on a downloaded preview
constexpr uint64_t kRequestTimeoutMs = 15000;
constexpr uint64_t kPrefetchLeadMs = 4000;  // start fetching this long before the swap is due
constexpr uint64_t kRetryMs = 5000;
constexpr int kSearchBatch = 24;      // random candidates per search (filtered by orientation)
constexpr int kFailsBeforeStatus = 3;  // keep "loading photo..." until this many failures in a row

std::string trimWs(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) ++a;
    return s.substr(a);
}

bool pageHasPhotoCard(const PageConfig &page) {
    for (const auto &row : page.rows) {
        for (const auto &col : row.columns) {
            std::string t = col.cardType;
            std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (t == "photo" || t == "immich_photo") return true;
        }
    }
    return false;
}
}  // namespace

void YadEngine::setupPhoto() {
    if (photo_.stream) photo_.stream->close();
    photo_.stream.reset();
    photo_.phase = PhotoJob::Phase::Idle;
    photo_.enabled = false;
    photo_.hasPending = false;
    photo_.pending.clear();
    photo_.candidates.clear();
    photo_.decodeQueued = false;
    std::string().swap(photo_.body);
    photo_.consecutiveFails = 0;
    photo_.diag = {};
    view_.setPhotoSource(&photo_.shown);

    const ImmichConfig &ic = config_.immich;
    if (ic.url.empty()) return;

    std::string key = trimWs(ic.apiKey);
    if (key.empty() && !ic.apiKeyEnv.empty()) key = trimWs(platform_.resolveEnv(ic.apiKeyEnv));
    if (key.empty() && !ic.apiKeyFile.empty()) {
        std::string path = ic.apiKeyFile;
        if (path.size() >= 2 && path[0] == '~' && path[1] == '/') {
            const std::string home = platform_.resolveEnv("HOME");
            if (!home.empty()) path = home + path.substr(1);
        }
        key = trimWs(platform_.readFileText(path));
    }

    std::string base = ic.url;
    while (!base.empty() && base.back() == '/') base.pop_back();
    photo_.base = ParsedUrl::parse(base, false);
    if (!photo_.base.valid) {
        snapshot_.set("immich.status", "immich: invalid url");
        return;
    }
    if (photo_.base.path == "/") photo_.base.path.clear();
    if (key.empty()) {
        snapshot_.set("immich.status", "immich: no api key");
        return;
    }
    photo_.apiKeyHeader = "x-api-key: " + key + "\r\n";
    photo_.enabled = true;
    photo_.diag.enabled = true;
    snapshot_.set("immich.status", "loading photo...");
    updatePhotoUsageForCurrentPage(platform_.nowMs());
}

void YadEngine::updatePhotoUsageForCurrentPage(uint64_t nowMs) {
    bool active = false;
    if (photo_.enabled && !config_.pages.empty()) {
        const int idx = std::clamp(view_.currentPage(), 0, static_cast<int>(config_.pages.size()) - 1);
        active = pageHasPhotoCard(config_.pages[idx]);
    }
    if (active && !photo_.activeOnPage) {
        // Entering the page: show a fresh photo promptly (the last one stays up meanwhile).
        photo_.nextAttemptMs = nowMs;
        if (photo_.hasPending) {
            photo_.shown = std::move(photo_.pending);
            photo_.pending.clear();
            photo_.hasPending = false;
        }
        photo_.shownAtMs = 0;
    }
    if (!active && photo_.stream) {
        photo_.stream->close();
        photo_.stream.reset();
        photo_.phase = PhotoJob::Phase::Idle;
    }
    photo_.activeOnPage = active;
    photo_.diag.activeOnPage = active;
}

YadEngine::PhotoDiag YadEngine::photoDiagnostics() const { return photo_.diag; }

// Called at the start of every frame, before anything is drawn: the only place the shown photo
// changes, so a frame never mixes two photos, and the only place the (slow) decode runs.
void YadEngine::beginPhotoFrame(uint64_t nowMs) {
    if (!photo_.enabled || !photo_.activeOnPage) return;
    decodeQueuedPhoto();
    const uint64_t interval = static_cast<uint64_t>(std::max(2000, config_.immich.intervalMs));
    if (photo_.hasPending && (photo_.shown.empty() || photo_.shownAtMs == 0 || nowMs >= photo_.shownAtMs + interval)) {
        photo_.shown = std::move(photo_.pending);
        photo_.pending.clear();
        photo_.hasPending = false;
        photo_.shownAtMs = nowMs;
        snapshot_.set("immich.status", "");
    }
}

void YadEngine::startPhotoRequest(uint64_t nowMs, bool search, const std::string &assetId) {
    const ImmichConfig &ic = config_.immich;
    photo_.reqUrl = photo_.base;
    std::string body;
    if (search) {
        photo_.reqUrl.path = photo_.base.path + "/api/search/random";
        cJSON *req = cJSON_CreateObject();
        cJSON_AddNumberToObject(req, "size", kSearchBatch);
        cJSON_AddStringToObject(req, "type", "IMAGE");
        if (ic.favoritesOnly) cJSON_AddBoolToObject(req, "isFavorite", true);
        if (!ic.albumIds.empty()) {
            cJSON *arr = cJSON_AddArrayToObject(req, "albumIds");
            for (const auto &a : ic.albumIds) cJSON_AddItemToArray(arr, cJSON_CreateString(a.c_str()));
        }
        if (char *txt = cJSON_PrintUnformatted(req)) {
            body = txt;
            cJSON_free(txt);
        }
        cJSON_Delete(req);
        photo_.phase = PhotoJob::Phase::Search;
        photo_.startMs = nowMs;
    } else {
        photo_.reqUrl.path = photo_.base.path + "/api/assets/" + assetId + "/thumbnail?size=" + ic.size;
        photo_.phase = PhotoJob::Phase::Fetch;
    }
    photo_.tx = buildHttpRequest(search ? "POST" : "GET", photo_.reqUrl, false, false, photo_.apiKeyHeader,
                                 body, search ? "application/json" : nullptr);
    photo_.http.reset();
    photo_.body.clear();
    photo_.bodyOverflow = false;
    photo_.bodyNoMem = false;
    photo_.deadlineMs = nowMs + kRequestTimeoutMs;
    photo_.stream = platform_.createStream();
    if (!photo_.stream || !photo_.stream->beginConnect(photo_.reqUrl.host, photo_.reqUrl.port,
                                                       photo_.reqUrl.isTls, ic.tlsVerify)) {
        photoFailed(nowMs, photo_.stream ? photo_.stream->lastError() : "stream alloc");
    }
}

void YadEngine::photoFailed(uint64_t nowMs, const std::string &err) {
    if (photo_.stream) {
        photo_.stream->close();
        photo_.stream.reset();
    }
    photo_.phase = PhotoJob::Phase::Idle;
    photo_.nextAttemptMs = nowMs + kRetryMs;
    ++photo_.diag.failCount;
    ++photo_.consecutiveFails;
    photo_.diag.lastError = err;
    if (photo_.shown.empty() && photo_.consecutiveFails >= kFailsBeforeStatus) {
        snapshot_.set("immich.status", "immich: " + err);
    }
}

void YadEngine::onPhotoResponse(uint64_t nowMs) {
    const int code = photo_.http.statusCode();
    if (photo_.stream) {
        photo_.stream->close();
        photo_.stream.reset();
    }
    if (photo_.http.state() != HttpResponseParser::State::Done || code < 200 || code >= 300) {
        photoFailed(nowMs, code > 0 ? ("http " + std::to_string(code)) : std::string("bad response"));
        return;
    }
    if (photo_.bodyOverflow) {
        photoFailed(nowMs, "photo too large");
        return;
    }
    if (photo_.bodyNoMem) {
        photo_.body.clear();
        photoFailed(nowMs, "no memory for download");
        return;
    }

    if (photo_.phase == PhotoJob::Phase::Search) {
        const std::string &want = config_.immich.orientation;
        photo_.candidates.clear();
        if (cJSON *doc = cJSON_ParseWithLength(photo_.body.data(), photo_.body.size())) {
            const cJSON *a = nullptr;
            cJSON_ArrayForEach(a, doc) {
                const cJSON *jid = cJSON_GetObjectItemCaseSensitive(a, "id");
                if (!cJSON_IsString(jid) || !jid->valuestring) continue;
                const std::string id = jid->valuestring;
                if (id.empty() || id.find_first_of("/?#& ") != std::string::npos) continue;
                const cJSON *jw = cJSON_GetObjectItemCaseSensitive(a, "width");
                const cJSON *jh = cJSON_GetObjectItemCaseSensitive(a, "height");
                if (!want.empty() && cJSON_IsNumber(jw) && cJSON_IsNumber(jh) && jw->valuedouble > 0 && jh->valuedouble > 0) {
                    const bool wide = jw->valuedouble > jh->valuedouble;
                    const bool tall = jh->valuedouble > jw->valuedouble;
                    if ((want == "landscape" && !wide) || (want == "portrait" && !tall)) continue;
                }
                photo_.candidates.push_back(id);
            }
            cJSON_Delete(doc);
        }
        if (photo_.candidates.empty()) {
            photoFailed(nowMs, want.empty() ? "no photo found" : ("no " + want + " photo found"));
            return;
        }
        const std::string id = photo_.candidates.back();
        photo_.candidates.pop_back();
        startPhotoRequest(nowMs, false, id);
        return;
    }

    // Fetch done: decode, fitted to the card.
    photo_.phase = PhotoJob::Phase::Idle;
    photo_.diag.lastBytes = photo_.body.size();
    photo_.diag.lastFetchMs = static_cast<uint32_t>(nowMs - photo_.startMs);
    int boxW = 0, boxH = 0;
    view_.photoBoxSize(boxW, boxH);
    if (boxW <= 0 || boxH <= 0) {
        boxW = view_.width();
        boxH = view_.height();
    }
    int srcW = 0, srcH = 0;
    if (!jpegDimensions(reinterpret_cast<const uint8_t *>(photo_.body.data()), photo_.body.size(), srcW, srcH)) {
        photoFailed(nowMs, "not a JPEG");
        return;
    }
    // Immich's width/height can disagree with the rendered preview (e.g. odd EXIF orientation):
    // re-check the real shape and quietly move on to the next candidate.
    const std::string &want = config_.immich.orientation;
    if ((want == "landscape" && srcW <= srcH) || (want == "portrait" && srcH <= srcW)) {
        photo_.body.clear();
        photo_.nextAttemptMs = nowMs;
        return;
    }
    // Decoding blocks for up to ~1 s on an MCU. Apps call step() between display strips, so doing it
    // here could freeze a half-sent frame; defer to the start of the next frame (beginFrame).
    photo_.decodeQueued = true;
}

void YadEngine::decodeQueuedPhoto() {
    if (!photo_.decodeQueued) return;
    photo_.decodeQueued = false;
    int boxW = 0, boxH = 0;
    view_.photoBoxSize(boxW, boxH);
    if (boxW <= 0 || boxH <= 0) {
        boxW = view_.width();
        boxH = view_.height();
    }
    int srcW = 0, srcH = 0;
    if (!jpegDimensions(reinterpret_cast<const uint8_t *>(photo_.body.data()), photo_.body.size(), srcW, srcH)) {
        photo_.body.clear();
        photoFailed(platform_.nowMs(), "not a JPEG");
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
    const size_t jpegLen = photo_.body.size();
    photo_.body.resize(photo_.body.capacity());
    const bool ok = platform_.decodeJpeg(reinterpret_cast<uint8_t *>(&photo_.body[0]), jpegLen,
                                         photo_.body.size(), outW, outH, img, err);
    const uint64_t t1 = platform_.nowMs();
    // Keep the download buffer's capacity for the next photo: reallocating a different-sized
    // multi-MB block every photo fragments PSRAM until large previews no longer fit.
    photo_.body.clear();
    photo_.diag.lastDecodeMs = static_cast<uint32_t>(t1 - t0);
    photo_.diag.srcW = srcW;
    photo_.diag.srcH = srcH;
    photo_.diag.outW = outW;
    photo_.diag.outH = outH;
    if (!ok || img.empty()) {
        photoFailed(t1, "decode: " + (err.empty() ? std::string("failed") : err));
        return;
    }
    ++photo_.diag.okCount;
    photo_.consecutiveFails = 0;
    photo_.diag.lastError.clear();
    photo_.pending = std::move(img);
    photo_.hasPending = true;
}

void YadEngine::stepPhoto(uint64_t nowMs) {
    if (!photo_.enabled || !photo_.activeOnPage) return;
    const uint64_t interval = static_cast<uint64_t>(std::max(2000, config_.immich.intervalMs));

    if (photo_.phase == PhotoJob::Phase::Idle) {
        const bool due = photo_.shown.empty() || photo_.shownAtMs == 0 ||
                         nowMs + kPrefetchLeadMs >= photo_.shownAtMs + interval;
        if (!photo_.hasPending && !photo_.decodeQueued && due && nowMs >= photo_.nextAttemptMs) {
            if (!photo_.candidates.empty()) {
                const std::string id = photo_.candidates.back();
                photo_.candidates.pop_back();
                photo_.startMs = nowMs;
                startPhotoRequest(nowMs, false, id);
            } else {
                startPhotoRequest(nowMs, true);
            }
        }
        return;
    }
    if (!photo_.stream) return;

    if (nowMs >= photo_.deadlineMs) {
        photoFailed(nowMs, "timeout");
        return;
    }
    const auto st = photo_.stream->pollConnect();
    if (st == ITcpTlsStream::State::Error || st == ITcpTlsStream::State::Idle) {
        photoFailed(nowMs, photo_.stream->lastError().empty() ? "connect failed" : photo_.stream->lastError());
        return;
    }
    if (st != ITcpTlsStream::State::Open) return;

    if (!photo_.tx.empty()) {
        const int nw = photo_.stream->write(reinterpret_cast<const uint8_t *>(photo_.tx.data()), photo_.tx.size());
        if (nw < 0) {
            photoFailed(nowMs, "write failed");
            return;
        }
        photo_.tx.erase(0, static_cast<size_t>(nw));
        if (!photo_.tx.empty()) return;
    }

    auto onBody = [this](const char *chunk, size_t len) {
        if (photo_.body.size() + len > kMaxPhotoBytes) {
            photo_.bodyOverflow = true;
            return;
        }
        if (photo_.bodyNoMem) return;
        // One buffer per photo download, kept between photos and only grown: sized up front from
        // Content-Length with room for the decoder's in-place baseline transcode, so decoding needs
        // no second multi-MB block. Growth only goes into a block the heap actually has (a failed
        // operator new aborts on targets built without exceptions).
        const size_t needed = photo_.body.size() + len;
        size_t want = 0;
        if (photo_.body.empty()) {
            const size_t cl = photo_.http.contentLength();
            if (cl > 0) want = jpegInPlaceCapacity(std::min(cl, kMaxPhotoBytes));
        }
        if (needed > photo_.body.capacity()) want = std::max(want, std::max(needed, photo_.body.capacity() * 2));
        if (want > photo_.body.capacity()) {
            // Nothing to keep yet: drop the old block first so the heap needn't hold both.
            if (photo_.body.empty()) std::string().swap(photo_.body);
            if (platform_.largestFreeBlock() < want + 64 * 1024) {
                photo_.bodyNoMem = true;
                return;
            }
            photo_.body.reserve(want);
        }
        photo_.body.append(chunk, len);
    };
    char buf[4096];
    for (int iter = 0; iter < 32; ++iter) {
        const int nr = photo_.stream->read(reinterpret_cast<uint8_t *>(buf), sizeof(buf));
        if (nr > 0) {
            const auto hs = photo_.http.feed(buf, static_cast<size_t>(nr), onBody);
            if (hs == HttpResponseParser::State::Done || hs == HttpResponseParser::State::Error) {
                onPhotoResponse(platform_.nowMs());
                return;
            }
        } else if (nr < 0) {
            photo_.http.finishEof(onBody);
            onPhotoResponse(platform_.nowMs());
            return;
        } else {
            return;
        }
    }
}

}  // namespace yad
