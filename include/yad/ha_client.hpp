#pragma once

#include "yad/config.hpp"
#include "yad/function_ref.hpp"
#include "yad/net_proto.hpp"
#include "yad/platform.hpp"
#include "yad/stream_pool.hpp"
#include "yad/text_buf.hpp"
#include "yad/types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace yad {

// Home Assistant's WebSocket API: authentication, the watched entities' states and changes.
// Messages are read in place (json_view.hpp) and replies built in a buffer sized when it is
// configured, so handling them allocates nothing.
class HaProtocol {
public:
    void configure(const std::string &token, const std::vector<std::string> &watchedEntities);
    void onConnected();
    void onDisconnected();

    bool isConnected() const { return connected_; }
    bool authFailed() const { return authFailed_; }
    const char *lastError() const { return lastError_.c_str(); }  // "" for none
    size_t watchedCount() const { return watched_.size(); }
    size_t replyCapacity() const { return out_.capacity(); }  // the biggest reply it sends

    // Handles one message; send(text) is called for each reply, with text valid during the call.
    // True when a watched entity's value changed.
    bool onTextMessage(std::string_view msg, FunctionRef<void(std::string_view)> send);

    // Keeps only the "ha." keys of `keys` (the ones cards read).
    void useKeys(const std::shared_ptr<const KeyTable> &keys) { states_.useKeys(keySubset(keys, "ha.")); }
    void mergeIntoSnapshot(Snapshot &out) const;
    // Forgets every entity state, e.g. once the connection has been down too long to trust them.
    void clearStates() { states_.clear(); }

private:
    bool isWatched(std::string_view entityId) const;
    void sendGetStatesAndSubscribe(FunctionRef<void(std::string_view)> send);

    std::string token_;
    std::vector<std::string> watched_;  // sorted
    std::string out_;                   // the reply being built; reserved for the biggest one
    bool connected_ = false;
    bool authenticated_ = false;
    bool authFailed_ = false;
    int nextId_ = 1;
    int getStatesId_ = -1;
    int subEntitiesId_ = -1;
    TextBuf<96> lastError_;
    Snapshot states_;
};

// Home Assistant WebSocket connection manager (owned as a direct value member by YadEngine).
class HaClient {
public:
    ~HaClient();

    void close();
    void useKeys(const std::shared_ptr<const KeyTable> &keys) { proto_.useKeys(keys); }
    void configure(IPlatform &platform,
                   StreamPool &streams,
                   const DashboardConfig &cfg,
                   bool delayInitialConnect);
    void step(IPlatform &platform, StreamPool &streams, uint64_t nowMs, Snapshot &snapshot);
    void mergeIntoSnapshot(Snapshot &out) const { proto_.mergeIntoSnapshot(out); }

    bool isEnabled() const { return enabled_; }
    bool isConnected() const { return proto_.isConnected(); }
    size_t largestMessage() const { return ws_.largestMessage(); }
    const char *lastError() const { return status_.c_str(); }

private:
    static std::string resolveToken(const IPlatform &platform, const HomeAssistantConfig &ha);

    HaProtocol proto_;
    ParsedUrl url_;
    bool tlsVerify_ = true;
    std::unique_ptr<ITcpTlsStream> stream_;
    WebSocketFramer ws_;
    std::string txPending_;
    TextBuf<64> status_;
    bool enabled_ = false;
    bool initialDelay_ = false;
    uint64_t nextReconnectMs_ = 0;
    uint64_t connectDeadlineMs_ = 0;  // connect through auth must finish by then; 0 = done
    uint64_t pingSentMs_ = 0;         // a ping waits for any reply since then; 0 = none pending
    uint64_t downSinceMs_ = 0;        // when the connection was lost; 0 = connected (or never was)
    bool statesCleared_ = false;      // the stale states were already dropped for this outage
    uint64_t nextPingMs_ = 0;
    uint32_t reconnectDelayMs_ = 2000;
};

}  // namespace yad
