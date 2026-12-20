#include "yad/ha_client.hpp"
#include "yad/ha_values.hpp"
#include "yad/json_view.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace yad {

namespace {

// Home Assistant connection setup: DNS + TCP + TLS + WebSocket upgrade + auth. Without it an
// unanswered SYN (e.g. a VPN route to a dead peer) keeps the stream "connecting" for the
// kernel's ~2 minutes, and a server that never answers the upgrade keeps it half-open forever.
constexpr uint64_t kHaConnectTimeoutMs = 10000;
// A ping (every 30 s) with no reply at all within this long means the link is dead; without it a
// silently dropped connection only errors once TCP gives up retransmitting (~15 minutes).
constexpr uint64_t kHaPongTimeoutMs = 10000;
// After this long disconnected, entity states are dropped so cards show "unknown" instead of
// stale values. Long enough that a quick reconnect doesn't flicker.
constexpr uint64_t kHaStaleAfterMs = 30000;

// A state as a number or bool; text ("unavailable", "home", "sunny") is an empty value.
SnapshotValue haStateValue(std::string_view t) {
    while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.remove_prefix(1);
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.remove_suffix(1);
    if (t == "on" || t == "true") return SnapshotValue::fromBool(true);
    if (t == "off" || t == "false") return SnapshotValue::fromBool(false);
    if (!t.empty() && t.size() < 32) {
        char buf[32];
        t.copy(buf, t.size());
        buf[t.size()] = '\0';
        char *end = nullptr;
        const double v = std::strtod(buf, &end);
        if (end == buf + t.size() && std::isfinite(v)) return SnapshotValue::fromDouble(v);
    }
    return SnapshotValue{};
}

bool applyHaStateAndAttrs(std::string_view entityId,
                          const json::Value &st,
                          const json::Value &attrs,
                          Snapshot &states) {
    KeyBuf<> key("ha.", entityId);
    const std::string_view id = key.view();  // "ha.<entity>"; attributes are "ha.<entity>.<name>"
    if (id.empty()) return false;
    key << ".";
    bool changed = false;
    if (st.isString()) {
        char text[64];
        const std::string_view t = st.text(text);
        changed |= states.setIfChanged(id, haStateValue(t));
        const WeatherCondition cond = weatherConditionFromText(t);
        const std::string_view condKey = key("condition");
        if (cond != WeatherCondition::None) {
            changed |= states.setIfChanged(condKey, SnapshotValue::fromDouble(static_cast<double>(cond)));
        } else if (states.contains(condKey)) {
            states.erase(condKey);
            changed = true;
        }
    } else if (st.isNumber()) {
        changed |= states.setIfChanged(id, SnapshotValue::fromDouble(st.number()));
    } else if (st.isBool()) {
        changed |= states.setIfChanged(id, SnapshotValue::fromBool(st.isTrue()));
    }

    attrs.forEachMember([&](const json::Value &k, const json::Value &a) {
        char name[96];
        const std::string_view attrName = k.text(name);
        if (a.isString()) {
            if (!isHaUnitAttribute(attrName)) return;  // friendly_name, icon, attribution, ...
            char unitText[32];
            const int unit = haUnitCode(a.text(unitText));
            if (unit == 0) return;
            changed |= states.setIfChanged(key(attrName), SnapshotValue::fromDouble(unit));
        } else if (a.isNumber()) {
            changed |= states.setIfChanged(key(attrName), SnapshotValue::fromDouble(a.number()));
        } else if (a.isBool()) {
            changed |= states.setIfChanged(key(attrName), SnapshotValue::fromBool(a.isTrue()));
        }
    });
    return changed;
}

}  // namespace

// ---------------- HaProtocol ----------------

void HaProtocol::configure(const std::string &token, const std::vector<std::string> &watchedEntities) {
    token_ = token;
    watched_.clear();
    for (const auto &e : watchedEntities) {
        if (!e.empty()) watched_.push_back(e);
    }
    std::sort(watched_.begin(), watched_.end());
    watched_.erase(std::unique(watched_.begin(), watched_.end()), watched_.end());
    // The biggest reply: auth (the token) or subscribe_entities (every entity id), each
    // character escaped at worst.
    size_t ids = 0;
    for (const auto &e : watched_) ids += 6 * e.size() + 3;
    out_.clear();
    out_.reserve(128 + std::max(6 * token_.size(), ids));
    authFailed_ = false;
    connected_ = false;
    authenticated_ = false;
    lastError_.clear();
}

void HaProtocol::onConnected() {
    authenticated_ = false;
    connected_ = false;
    lastError_.clear();
}

void HaProtocol::onDisconnected() {
    connected_ = false;
    authenticated_ = false;
}

bool HaProtocol::isWatched(std::string_view entityId) const {
    if (watched_.empty()) return true;
    auto it = std::lower_bound(watched_.begin(), watched_.end(), entityId,
                               [](const std::string &a, std::string_view b) { return std::string_view(a) < b; });
    return it != watched_.end() && std::string_view(*it) == entityId;
}

void HaProtocol::sendGetStatesAndSubscribe(FunctionRef<void(std::string_view)> send) {
    char msg[96];
    getStatesId_ = nextId_++;
    send(std::string_view(msg, static_cast<size_t>(std::snprintf(msg, sizeof(msg),
                                                                   R"({"id":%d,"type":"get_states"})", getStatesId_))));
    const int subId = nextId_++;
    send(std::string_view(msg, static_cast<size_t>(std::snprintf(
                                   msg, sizeof(msg), R"({"id":%d,"type":"subscribe_events","event_type":"state_changed"})",
                                   subId))));
}

bool HaProtocol::onTextMessage(std::string_view msg, FunctionRef<void(std::string_view)> send) {
    const json::Value obj = json::parse(msg);
    if (!obj.isObject()) return false;
    const json::Value type = obj.get("type");

    // A state object of get_states or a state_changed event (the legacy API).
    auto applyEntity = [&](const json::Value &stateObj) {
        if (!stateObj.isObject()) return false;
        char id[160];
        const json::Value ent = stateObj.get("entity_id");
        if (!ent.isString()) return false;
        const std::string_view entityId = ent.text(id);
        if (!isWatched(entityId)) return false;
        return applyHaStateAndAttrs(entityId, stateObj.get("state"), stateObj.get("attributes"), states_);
    };

    if (type.equals("auth_required")) {
        out_.assign(R"({"type":"auth","access_token":)");
        json::appendString(out_, token_);
        out_.push_back('}');
        send(out_);
        return false;
    }

    if (type.equals("auth_ok")) {
        authenticated_ = true;
        connected_ = true;
        getStatesId_ = -1;
        subEntitiesId_ = -1;

        if (!watched_.empty()) {
            // Use subscribe_entities filtered strictly to watched_ (~1-2 KB initial snapshot
            // instead of a 500 KB - 2 MB full get_states dump + house-wide event firehose).
            subEntitiesId_ = nextId_++;
            char head[64];
            std::snprintf(head, sizeof(head), R"({"id":%d,"type":"subscribe_entities","entity_ids":[)", subEntitiesId_);
            out_.assign(head);
            for (size_t i = 0; i < watched_.size(); ++i) {
                if (i > 0) out_.push_back(',');
                json::appendString(out_, watched_[i]);
            }
            out_.append("]}");
            send(out_);
        } else {
            sendGetStatesAndSubscribe(send);
        }
        return true;
    }

    if (type.equals("auth_invalid")) {
        authFailed_ = true;
        connected_ = false;
        char text[96];
        const json::Value m = obj.get("message");
        lastError_ = m.isString() ? m.text(text) : std::string_view("Authentication invalid");
        return false;
    }

    if (type.equals("result")) {
        const json::Value idItem = obj.get("id");
        const bool ok = obj.get("success").isTrue();
        const int respId = idItem.isNumber() ? static_cast<int>(idItem.number()) : -1;
        if (respId == subEntitiesId_ && !ok) {
            // Fallback for very old Home Assistant (< 2022.4) without subscribe_entities
            subEntitiesId_ = -1;
            sendGetStatesAndSubscribe(send);
            return false;
        }
        if (respId == getStatesId_ && ok) {
            bool changed = false;
            obj.get("result").forEachItem([&](const json::Value &st) { changed |= applyEntity(st); });
            return changed;
        }
        return false;
    }

    if (type.equals("event")) {
        const json::Value idItem = obj.get("id");
        const int evId = idItem.isNumber() ? static_cast<int>(idItem.number()) : -1;
        const json::Value ev = obj.get("event");

        // Compact subscribe_entities payload ("a" = added initial states, "c" = delta changes)
        if (ev.isObject() && (evId == subEntitiesId_ || !ev.get("event_type").valid())) {
            bool changed = false;
            char id[160];
            ev.get("a").forEachMember([&](const json::Value &k, const json::Value &ent) {
                if (!ent.isObject()) return;
                const std::string_view entityId = k.text(id);
                if (!isWatched(entityId)) return;
                changed |= applyHaStateAndAttrs(entityId, ent.get("s"), ent.get("a"), states_);
            });
            ev.get("c").forEachMember([&](const json::Value &k, const json::Value &ent) {
                if (!ent.isObject()) return;
                const std::string_view entityId = k.text(id);
                if (!isWatched(entityId)) return;
                const json::Value plus = ent.get("+");
                const json::Value &src = plus.isObject() ? plus : ent;
                changed |= applyHaStateAndAttrs(entityId, src.get("s"), src.get("a"), states_);
            });
            return changed;
        }

        if (ev.isObject() && ev.get("event_type").equals("state_changed")) {
            const json::Value newState = ev.get("data").get("new_state");
            if (newState.isObject()) return applyEntity(newState);
        }
    }

    return false;
}

void HaProtocol::mergeIntoSnapshot(Snapshot &out) const {
    out.set("ha._connected", connected_);  // e.g. a sensor_dot showing the link
    out.mergeFrom(states_);
}

// ---------------- HaClient ----------------

HaClient::~HaClient() { close(); }

void HaClient::close() {
    if (stream_) stream_->close();
}

std::string HaClient::resolveToken(const IPlatform &platform, const HomeAssistantConfig &ha) {
    auto trimCopy = [](std::string s) {
        size_t a = 0;
        while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
        size_t b = s.size();
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
        return s.substr(a, b - a);
    };

    if (!ha.token.empty()) return trimCopy(ha.token);
    if (!ha.tokenEnv.empty()) {
        const std::string env = trimCopy(platform.resolveEnv(ha.tokenEnv));
        if (!env.empty()) return env;
    }
    if (!ha.tokenFile.empty()) {
        std::string path = ha.tokenFile;
        if (path.size() >= 2 && path[0] == '~' && path[1] == '/') {
            const std::string home = platform.resolveEnv("HOME");
            if (!home.empty()) path = home + path.substr(1);
        }
        const std::string raw = trimCopy(platform.readFileText(path));
        if (!raw.empty()) {
            if (path.size() > 5 && path.substr(path.size() - 5) == ".json") {
                const json::Value doc = json::parse(raw);
                const json::Value tk = doc.get("token");
                if (tk.isString()) {
                    std::string buf(tk.raw().size(), '\0');
                    const std::string_view decoded = tk.text(buf.data(), buf.size());
                    buf.resize(decoded.size());
                    const std::string res = trimCopy(std::move(buf));
                    if (!res.empty()) return res;
                }
            }
            return raw;
        }
    }
    return {};
}

void HaClient::configure(IPlatform &platform,
                         StreamPool &streams,
                         const DashboardConfig &cfg,
                         bool delayInitialConnect) {
    if (stream_) {
        streams.put(stream_);
    }
    ws_.reset();
    txPending_.clear();
    enabled_ = false;
    status_.clear();
    tlsVerify_ = cfg.homeAssistant.tlsVerify;

    const std::string token = resolveToken(platform, cfg.homeAssistant);
    proto_.configure(token, extractWatchedEntities(cfg));

    if (cfg.homeAssistant.url.empty()) {
        status_ = "no URL";
        return;
    }
    if (token.empty()) {
        status_ = "no token";
        return;
    }

    url_ = ParsedUrl::parse(cfg.homeAssistant.url, true);
    if (!url_.valid) {
        status_ = "invalid URL";
        return;
    }
    if (url_.path.empty() || url_.path == "/") {
        url_.path = "/api/websocket";
    }

    enabled_ = true;
    initialDelay_ = delayInitialConnect;
    reconnectDelayMs_ = 2000;
    nextReconnectMs_ = 0;
    pingSentMs_ = 0;
    downSinceMs_ = 0;
    statesCleared_ = false;
    status_ = "connecting...";
    // Buffers for the link, sized now: the upgrade request or a reply (with its frame header),
    // and the messages coming in. The first one is the watched entities' states, a few hundred
    // bytes each; a bigger message grows the buffer once, and it keeps that size.
    txPending_.reserve(1024 + url_.host.size() + url_.path.size() + proto_.replyCapacity());
    ws_.reserve(std::max<size_t>(4096, 512 * proto_.watchedCount()));
}

void HaClient::step(IPlatform &platform, StreamPool &streams, uint64_t nowMs, Snapshot &snapshot) {
    if (!enabled_ || proto_.authFailed()) return;

    if (downSinceMs_ != 0 && !statesCleared_ && nowMs - downSinceMs_ >= kHaStaleAfterMs) {
        proto_.clearStates();
        snapshot.erasePrefix("ha.");
        statesCleared_ = true;
    }

    if (initialDelay_) {
        initialDelay_ = false;
        // Let initial cold DNS/ARP + exporter warmup finish before starting TLS 1.3 handshake!
        nextReconnectMs_ = nowMs + 3000ULL;
        return;
    }

    auto scheduleReconnect = [&](std::string_view err) {
        status_ = err.empty() ? std::string_view("disconnected") : err;  // before the stream (err may be its text) goes
        if (stream_) {
            streams.put(stream_);
        }
        proto_.onDisconnected();
        ws_.reset();
        txPending_.clear();
        pingSentMs_ = 0;
        if (downSinceMs_ == 0) downSinceMs_ = nowMs;
        nextReconnectMs_ = nowMs + reconnectDelayMs_;
        reconnectDelayMs_ = std::min<uint32_t>(30000, reconnectDelayMs_ * 2);
    };

    if (!stream_) {
        if (nowMs < nextReconnectMs_) return;
        stream_ = streams.take(platform);
        if (!stream_ || !stream_->beginConnect(url_.host, url_.port, url_.isTls, tlsVerify_)) {
            scheduleReconnect(stream_ ? stream_->lastError() : "stream init failed");
            return;
        }
        ws_.reset();
        uint8_t rnd[16];
        platform.fillRandom(rnd, sizeof(rnd));
        txPending_.clear();
        ws_.appendUpgradeRequest(txPending_, url_, rnd);
        proto_.onConnected();
        connectDeadlineMs_ = nowMs + kHaConnectTimeoutMs;
    }

    const auto st = stream_->pollConnect();
    if (st == ITcpTlsStream::State::Error || st == ITcpTlsStream::State::Idle) {
        scheduleReconnect(stream_->lastError());
        return;
    }
    if (st != ITcpTlsStream::State::Open) {
        if (nowMs >= connectDeadlineMs_) scheduleReconnect("connect timeout");
        return;
    }
    // The deadline also covers the WebSocket upgrade and auth: a server that accepts the
    // connection but never answers would otherwise keep it half-open forever.
    if (!proto_.isConnected() && connectDeadlineMs_ != 0 && nowMs >= connectDeadlineMs_) {
        scheduleReconnect("handshake timeout");
        return;
    }

    if (pingSentMs_ != 0 && nowMs - pingSentMs_ >= kHaPongTimeoutMs) {
        scheduleReconnect("ping timeout");
        return;
    }
    if (proto_.isConnected() && nowMs >= nextPingMs_) {
        uint8_t mask[4];
        platform.fillRandom(mask, sizeof(mask));
        ws_.appendPingFrame(txPending_, mask);
        nextPingMs_ = nowMs + 30000;
        if (pingSentMs_ == 0) pingSentMs_ = nowMs;
    }

    if (!txPending_.empty()) {
        const int nw = stream_->write(reinterpret_cast<const uint8_t *>(txPending_.data()), txPending_.size());
        if (nw < 0) {
            scheduleReconnect(stream_->lastError());
            return;
        }
        if (nw > 0) txPending_.erase(0, static_cast<size_t>(nw));
    }

    char buf[4096];
    for (int iter = 0; iter < 8; ++iter) {
        const int nr = stream_->read(reinterpret_cast<uint8_t *>(buf), sizeof(buf));
        if (nr > 0) {
            pingSentMs_ = 0;  // anything from the server (pong or event) proves the link is alive
            ws_.feed(
                buf,
                static_cast<size_t>(nr),
                [&](std::string_view textMsg) {
                    proto_.onTextMessage(textMsg, [&](std::string_view reply) {
                        uint8_t mask[4];
                        platform.fillRandom(mask, sizeof(mask));
                        ws_.appendTextFrame(txPending_, reply, mask);
                    });
                    if (proto_.isConnected()) {
                        status_ = "connected";
                        reconnectDelayMs_ = 2000;
                        downSinceMs_ = 0;
                        statesCleared_ = false;
                        connectDeadlineMs_ = 0;
                        if (nextPingMs_ == 0) nextPingMs_ = nowMs + 30000;
                    } else if (proto_.authFailed()) {
                        status_ = proto_.lastError();
                    }
                },
                txPending_);

            if (ws_.state() == WebSocketFramer::State::Closed || ws_.state() == WebSocketFramer::State::Error) {
                scheduleReconnect("ws closed");
                return;
            }
            if (proto_.authFailed()) {
                streams.put(stream_);
                return;
            }
        } else if (nr < 0) {
            scheduleReconnect(stream_->lastError());
            return;
        } else {
            break;
        }
    }

    if (!txPending_.empty()) {
        const int nw = stream_->write(reinterpret_cast<const uint8_t *>(txPending_.data()), txPending_.size());
        if (nw > 0) txPending_.erase(0, static_cast<size_t>(nw));
    }
}

}  // namespace yad
