#include "yad/posix_platform.hpp"

#ifndef YAD_HAVE_PIPEWIRE

namespace yad {

std::unique_ptr<IPipeWireProvider> PosixPlatform::createPipeWireProvider() {
    return nullptr;
}

}  // namespace yad

#else

#include <pipewire/impl.h>
#include <pipewire/extensions/profiler.h>
#include <spa/param/profiler.h>
#include <spa/pod/iter.h>
#include <spa/pod/parser.h>
#include <spa/utils/dict.h>
#include <spa/utils/string.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace yad {

namespace {

constexpr uint64_t kWindow1mMs = 60ULL * 1000ULL;
constexpr uint64_t kWindow10mMs = 10ULL * 60ULL * 1000ULL;

static uint64_t steadyNowMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

static std::string_view trimView(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

static bool equalsNoCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    }
    return true;
}

static bool containsNoCase(std::string_view hay, std::string_view needle) {
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        if (equalsNoCase(hay.substr(i, needle.size()), needle)) return true;
    }
    return false;
}

// Case-insensitive, on views: it runs for every node on every frame.
static bool matchesNodeFilter(std::string_view nodeName,
                              std::string_view mediaClass,
                              std::string_view rawFilter,
                              bool isInput) {
    std::string_view filter = trimView(rawFilter);
    if (filter.empty()) {
        filter = isInput ? "alsa_input." : "alsa_output.";
    }

    const std::string_view name = trimView(nodeName);
    const std::string_view cls = trimView(mediaClass);

    if (equalsNoCase(filter, "*") || equalsNoCase(filter, "all")) {
        if (!cls.empty()) {
            const std::string_view want = isInput ? "audio/source" : "audio/sink";
            return equalsNoCase(cls.substr(0, want.size()), want);
        }
        return containsNoCase(name, isInput ? "alsa_input." : "alsa_output.");
    }

    // Support '+' or ',' separated substring patterns (matching net_activity / disk_activity syntax).
    size_t pos = 0;
    while (pos <= filter.size()) {
        const size_t sep = filter.find_first_of("+,", pos);
        const std::string_view pat =
            trimView(filter.substr(pos, sep == std::string_view::npos ? std::string_view::npos : sep - pos));
        if (!pat.empty() && containsNoCase(name, pat)) {
            return true;
        }
        if (sep == std::string_view::npos) break;
        pos = sep + 1;
    }
    return false;
}

static bool parseProfilerInfo(const struct spa_pod *pod, uint32_t &outXrunCount) {
    struct spa_pod_parser parser;
    struct spa_pod_frame frame;
    spa_pod_parser_pod(&parser, pod);
    if (spa_pod_parser_push_struct(&parser, &frame) < 0) return false;

    int64_t counter = 0;
    float load0 = 0.0f, load1 = 0.0f, load2 = 0.0f;
    int32_t xruns = 0;
    if (spa_pod_parser_get_long(&parser, &counter) < 0 ||
        spa_pod_parser_get_float(&parser, &load0) < 0 ||
        spa_pod_parser_get_float(&parser, &load1) < 0 ||
        spa_pod_parser_get_float(&parser, &load2) < 0) {
        spa_pod_parser_pop(&parser, &frame);
        return false;
    }
    const bool hasXrun = (spa_pod_parser_get_int(&parser, &xruns) >= 0);
    spa_pod_parser_pop(&parser, &frame);
    if (!hasXrun || xruns < 0) return false;
    outXrunCount = static_cast<uint32_t>(xruns);
    return true;
}

static bool parseNodeBlock(const struct spa_pod *pod,
                           uint32_t &outId,
                           std::string &outName,
                           bool &outHasXrun,
                           uint32_t &outXrunCount) {
    struct spa_pod_parser parser;
    struct spa_pod_frame frame;
    spa_pod_parser_pod(&parser, pod);
    if (spa_pod_parser_push_struct(&parser, &frame) < 0) return false;

    int32_t id = 0;
    const char *name = nullptr;
    int64_t prevSig = 0, sig = 0, awake = 0, finish = 0;
    int32_t status = 0;
    struct spa_fraction latency{};
    int32_t xruns = 0;

    if (spa_pod_parser_get_int(&parser, &id) < 0 ||
        spa_pod_parser_get_string(&parser, &name) < 0 ||
        spa_pod_parser_get_long(&parser, &prevSig) < 0 ||
        spa_pod_parser_get_long(&parser, &sig) < 0 ||
        spa_pod_parser_get_long(&parser, &awake) < 0 ||
        spa_pod_parser_get_long(&parser, &finish) < 0 ||
        spa_pod_parser_get_int(&parser, &status) < 0 ||
        spa_pod_parser_get_fraction(&parser, &latency) < 0) {
        spa_pod_parser_pop(&parser, &frame);
        return false;
    }

    outHasXrun = (spa_pod_parser_get_int(&parser, &xruns) >= 0 && xruns >= 0);
    outXrunCount = outHasXrun ? static_cast<uint32_t>(xruns) : 0u;
    spa_pod_parser_pop(&parser, &frame);

    if (id < 0) return false;
    outId = static_cast<uint32_t>(id);
    outName = name ? std::string(name) : std::string();
    return true;
}

static const char *lookupNodeName(const struct spa_dict *props) {
    if (!props) return nullptr;
    static const char *const kKeys[] = {
        PW_KEY_NODE_NAME,
        PW_KEY_NODE_DESCRIPTION,
        PW_KEY_APP_NAME,
        PW_KEY_MEDIA_NAME,
    };
    for (const char *key : kKeys) {
        if (const char *v = spa_dict_lookup(props, key)) return v;
    }
    return nullptr;
}

class PipeWireMonitor final : public IPipeWireProvider {
public:
    PipeWireMonitor() {
        pw_init(nullptr, nullptr);
        pwInited_ = true;

        loop_ = pw_thread_loop_new("yad-pipewire", nullptr);
        if (!loop_) return;

        context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
        if (!context_) {
            pw_thread_loop_destroy(loop_);
            loop_ = nullptr;
            return;
        }
        pw_context_load_module(context_, PW_EXTENSION_MODULE_PROFILER, nullptr, nullptr);

        coreEvents_ = {};
        coreEvents_.version = PW_VERSION_CORE_EVENTS;
        coreEvents_.done = &PipeWireMonitor::onCoreDone;
        coreEvents_.error = &PipeWireMonitor::onCoreError;

        registryEvents_ = {};
        registryEvents_.version = PW_VERSION_REGISTRY_EVENTS;
        registryEvents_.global = &PipeWireMonitor::onRegistryGlobal;
        registryEvents_.global_remove = &PipeWireMonitor::onRegistryGlobalRemove;

        profilerEvents_ = {};
        profilerEvents_.version = PW_VERSION_PROFILER_EVENTS;
        profilerEvents_.profile = &PipeWireMonitor::onProfilerProfile;

        profilerProxyEvents_ = {};
        profilerProxyEvents_.version = PW_VERSION_PROXY_EVENTS;
        profilerProxyEvents_.removed = &PipeWireMonitor::onProfilerRemoved;
        profilerProxyEvents_.destroy = &PipeWireMonitor::onProfilerDestroyed;

        reconnectTimer_ = pw_loop_add_timer(pw_thread_loop_get_loop(loop_),
                                            &PipeWireMonitor::onTimer, this);
        if (reconnectTimer_) {
            armTimerMs(1);
        }

        if (pw_thread_loop_start(loop_) != 0) {
            if (reconnectTimer_) {
                pw_loop_destroy_source(pw_thread_loop_get_loop(loop_), reconnectTimer_);
                reconnectTimer_ = nullptr;
            }
            pw_context_destroy(context_);
            context_ = nullptr;
            pw_thread_loop_destroy(loop_);
            loop_ = nullptr;
        }
    }

    ~PipeWireMonitor() override {
        if (loop_) {
            pw_thread_loop_lock(loop_);
            shuttingDown_ = true;
            if (reconnectTimer_) {
                pw_loop_destroy_source(pw_thread_loop_get_loop(loop_), reconnectTimer_);
                reconnectTimer_ = nullptr;
            }
            teardownConnectionOnLoop();
            pw_thread_loop_unlock(loop_);

            pw_thread_loop_stop(loop_);
            if (context_) {
                pw_context_destroy(context_);
                context_ = nullptr;
            }
            pw_thread_loop_destroy(loop_);
            loop_ = nullptr;
        }
        if (pwInited_) {
            pw_deinit();
            pwInited_ = false;
        }
    }

    PipeWireErrorCounts queryErrors(std::string_view outMatch, std::string_view inMatch) override {
        std::lock_guard<std::mutex> lock(mu_);
        const uint64_t nowMs = steadyNowMs();
        pruneEventsLocked(nowMs);

        PipeWireErrorCounts out;
        out.connected = connected_;

        for (const auto &kv : totals_) {
            const std::string &name = kv.first;
            const NodeTotal &nt = kv.second;
            if (matchesNodeFilter(name, nt.mediaClass, outMatch, false)) {
                out.outTotal += nt.count;
            }
            if (matchesNodeFilter(name, nt.mediaClass, inMatch, true)) {
                out.inTotal += nt.count;
            }
        }

        for (const auto &ev : events_) {
            const uint64_t age = (nowMs >= ev.timeMs) ? (nowMs - ev.timeMs) : 0ULL;
            if (age > kWindow10mMs) continue;
            const bool in1m = (age <= kWindow1mMs);
            if (matchesNodeFilter(ev.nodeName, ev.mediaClass, outMatch, false)) {
                out.out10m += ev.delta;
                if (in1m) out.out1m += ev.delta;
            }
            if (matchesNodeFilter(ev.nodeName, ev.mediaClass, inMatch, true)) {
                out.in10m += ev.delta;
                if (in1m) out.in1m += ev.delta;
            }
        }

        return out;
    }

    void resetErrors(std::string_view outMatch, std::string_view inMatch) override {
        std::lock_guard<std::mutex> lock(mu_);
        auto matchesEither = [&](const std::string &name, const std::string &mediaClass) {
            return matchesNodeFilter(name, mediaClass, outMatch, false) ||
                   matchesNodeFilter(name, mediaClass, inMatch, true);
        };

        for (auto &kv : totals_) {
            if (matchesEither(kv.first, kv.second.mediaClass)) {
                kv.second.count = 0;
            }
        }

        for (auto it = events_.begin(); it != events_.end();) {
            if (matchesEither(it->nodeName, it->mediaClass)) {
                it = events_.erase(it);
            } else {
                ++it;
            }
        }

        // Prevent suspended nodes that existed at initial connect from seeding stale pre-reset
        // counts when they later wake up and emit their first profile block.
        for (auto &kv : nodesById_) {
            ActiveNode &node = kv.second;
            if (matchesEither(node.name, node.mediaClass)) {
                node.suppressInitialTotal = true;
            }
        }
    }

private:
    struct ActiveNode {
        std::string name;
        std::string mediaClass;
        bool existedAtInitialConnect = false;
        bool suppressInitialTotal = false;
        bool hasBaseline = false;
        uint32_t lastSeenXrun = 0;
    };

    struct NodeTotal {
        std::string mediaClass;
        uint32_t count = 0;
    };

    struct ErrorEvent {
        uint64_t timeMs = 0;
        std::string nodeName;
        std::string mediaClass;
        uint32_t delta = 0;
    };

    void armTimerMs(uint64_t delayMs) {
        if (!loop_ || !reconnectTimer_ || shuttingDown_) return;
        struct timespec val{};
        val.tv_sec = static_cast<time_t>(delayMs / 1000ULL);
        val.tv_nsec = static_cast<long>((delayMs % 1000ULL) * 1000000ULL);
        struct timespec zero{};
        pw_loop_update_timer(pw_thread_loop_get_loop(loop_), reconnectTimer_, &val, &zero, false);
    }

    void teardownConnectionOnLoop() {
        if (profiler_) {
            pw_proxy_destroy(profiler_);
            profiler_ = nullptr;
        }
        if (registry_) {
            spa_hook_remove(&registryListener_);
            pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(registry_));
            registry_ = nullptr;
        }
        if (core_) {
            spa_hook_remove(&coreListener_);
            pw_core_disconnect(core_);
            core_ = nullptr;
        }
        syncSeq_ = -1;
        needReconnect_ = false;

        std::lock_guard<std::mutex> lock(mu_);
        connected_ = false;
        initialSyncDone_ = false;
        nodesById_.clear();
    }

    void tryConnectOnLoop() {
        if (shuttingDown_ || !context_) return;
        if (core_ && !needReconnect_) return;
        if (core_) teardownConnectionOnLoop();

        static constexpr char kRemoteName[] = "[" PW_DEFAULT_REMOTE "-manager," PW_DEFAULT_REMOTE "]";
        core_ = pw_context_connect(
            context_,
            pw_properties_new(PW_KEY_REMOTE_INTENTION, "manager",
                              PW_KEY_REMOTE_NAME, kRemoteName,
                              nullptr),
            0);
        if (!core_) {
            armTimerMs(2000);
            return;
        }

        spa_zero(coreListener_);
        pw_core_add_listener(core_, &coreListener_, &coreEvents_, this);

        registry_ = pw_core_get_registry(core_, PW_VERSION_REGISTRY, 0);
        if (!registry_) {
            teardownConnectionOnLoop();
            armTimerMs(2000);
            return;
        }
        spa_zero(registryListener_);
        pw_registry_add_listener(registry_, &registryListener_, &registryEvents_, this);

        syncSeq_ = pw_core_sync(core_, PW_ID_CORE, 0);
    }

    void pruneEventsLocked(uint64_t nowMs) {
        while (!events_.empty()) {
            const uint64_t t = events_.front().timeMs;
            if (nowMs >= t && (nowMs - t) > kWindow10mMs) {
                events_.pop_front();
            } else {
                break;
            }
        }
    }

    void recordSample(uint32_t id, const std::string &blockName, uint32_t xrunCount, uint64_t nowMs) {
        std::lock_guard<std::mutex> lock(mu_);
        auto &node = nodesById_[id];
        if (node.name.empty()) {
            node.name = !blockName.empty() ? blockName : std::to_string(id);
            node.existedAtInitialConnect = (!hasEverSynced_ && !initialSyncDone_);
        }

        if (!node.hasBaseline) {
            node.hasBaseline = true;
            node.lastSeenXrun = xrunCount;
            if (xrunCount > 0) {
                auto &nt = totals_[node.name];
                if (!node.mediaClass.empty()) nt.mediaClass = node.mediaClass;
                if (node.existedAtInitialConnect) {
                    // Historical xruns from before the dashboard started count toward "since start"
                    // only (unless the user already clicked Reset), not toward the 1m/10m windows.
                    if (!node.suppressInitialTotal) {
                        nt.count += xrunCount;
                    }
                } else {
                    nt.count += xrunCount;
                    events_.push_back({nowMs, node.name, node.mediaClass, xrunCount});
                    pruneEventsLocked(nowMs);
                }
            }
            return;
        }

        if (xrunCount > node.lastSeenXrun) {
            const uint32_t delta = xrunCount - node.lastSeenXrun;
            node.lastSeenXrun = xrunCount;
            auto &nt = totals_[node.name];
            if (!node.mediaClass.empty()) nt.mediaClass = node.mediaClass;
            nt.count += delta;
            events_.push_back({nowMs, node.name, node.mediaClass, delta});
            pruneEventsLocked(nowMs);
        }
        // Transient drops (xrunCount < lastSeenXrun) are ignored so lastSeenXrun stays monotonic.
    }

    static void onTimer(void *data, uint64_t /*expirations*/) {
        auto *self = static_cast<PipeWireMonitor *>(data);
        self->tryConnectOnLoop();
    }

    static void onCoreDone(void *data, uint32_t id, int seq) {
        auto *self = static_cast<PipeWireMonitor *>(data);
        if (id == PW_ID_CORE && seq == self->syncSeq_) {
            std::lock_guard<std::mutex> lock(self->mu_);
            self->initialSyncDone_ = true;
            self->hasEverSynced_ = true;
        }
    }

    static void onCoreError(void *data, uint32_t id, int /*seq*/, int res, const char * /*message*/) {
        auto *self = static_cast<PipeWireMonitor *>(data);
        if (id == PW_ID_CORE && (res == -EPIPE || res == -ECONNRESET)) {
            {
                std::lock_guard<std::mutex> lock(self->mu_);
                self->connected_ = false;
            }
            self->needReconnect_ = true;
            self->armTimerMs(1000);
        }
    }

    static void onProfilerRemoved(void *data) {
        auto *self = static_cast<PipeWireMonitor *>(data);
        if (self->profiler_) {
            pw_proxy_destroy(self->profiler_);
        }
    }

    static void onProfilerDestroyed(void *data) {
        auto *self = static_cast<PipeWireMonitor *>(data);
        spa_hook_remove(&self->profilerProxyListener_);
        spa_hook_remove(&self->profilerListener_);
        self->profiler_ = nullptr;
        std::lock_guard<std::mutex> lock(self->mu_);
        self->connected_ = false;
    }

    static void onRegistryGlobal(void *data,
                                 uint32_t id,
                                 uint32_t /*permissions*/,
                                 const char *type,
                                 uint32_t /*version*/,
                                 const struct spa_dict *props) {
        auto *self = static_cast<PipeWireMonitor *>(data);
        if (spa_streq(type, PW_TYPE_INTERFACE_Node)) {
            const char *name = lookupNodeName(props);
            const char *mediaClass = props ? spa_dict_lookup(props, PW_KEY_MEDIA_CLASS) : nullptr;
            std::lock_guard<std::mutex> lock(self->mu_);
            ActiveNode &node = self->nodesById_[id];
            node.name = name ? std::string(name) : std::to_string(id);
            node.mediaClass = mediaClass ? std::string(mediaClass) : std::string();
            node.existedAtInitialConnect = (!self->hasEverSynced_ && !self->initialSyncDone_);
        } else if (spa_streq(type, PW_TYPE_INTERFACE_Profiler)) {
            if (self->profiler_ != nullptr) return;
            struct pw_proxy *proxy = static_cast<struct pw_proxy *>(
                pw_registry_bind(self->registry_, id, type, PW_VERSION_PROFILER, 0));
            if (!proxy) return;
            self->profiler_ = proxy;
            spa_zero(self->profilerProxyListener_);
            spa_zero(self->profilerListener_);
            pw_proxy_add_listener(proxy, &self->profilerProxyListener_, &self->profilerProxyEvents_, self);
            pw_proxy_add_object_listener(proxy, &self->profilerListener_, &self->profilerEvents_, self);
            std::lock_guard<std::mutex> lock(self->mu_);
            self->connected_ = true;
        }
    }

    static void onRegistryGlobalRemove(void *data, uint32_t id) {
        auto *self = static_cast<PipeWireMonitor *>(data);
        std::lock_guard<std::mutex> lock(self->mu_);
        self->nodesById_.erase(id);
    }

    static void onProfilerProfile(void *data, const struct spa_pod *pod) {
        auto *self = static_cast<PipeWireMonitor *>(data);
        if (!pod || pod->type != SPA_TYPE_Struct) return;

        const uint64_t nowMs = steadyNowMs();
        const void *structBody = SPA_POD_BODY(pod);
        const uint32_t structSize = SPA_POD_BODY_SIZE(pod);

        for (const struct spa_pod *o = static_cast<const struct spa_pod *>(structBody);
             spa_pod_is_inside(structBody, structSize, o);
             o = static_cast<const struct spa_pod *>(spa_pod_next(o))) {
            if (!spa_pod_is_object_type(o, SPA_TYPE_OBJECT_Profiler)) continue;

            const auto *obj = reinterpret_cast<const struct spa_pod_object *>(o);
            bool hasInfoXrun = false;
            uint32_t infoXrun = 0;

            for (const struct spa_pod_prop *p = spa_pod_prop_first(&obj->body);
                 spa_pod_prop_is_inside(&obj->body, o->size, p);
                 p = spa_pod_prop_next(p)) {
                if (p->key == SPA_PROFILER_info) {
                    hasInfoXrun = parseProfilerInfo(&p->value, infoXrun);
                } else if (p->key == SPA_PROFILER_driverBlock || p->key == SPA_PROFILER_followerBlock) {
                    uint32_t id = 0;
                    std::string name;
                    bool hasBlockXrun = false;
                    uint32_t blockXrun = 0;
                    if (!parseNodeBlock(&p->value, id, name, hasBlockXrun, blockXrun)) continue;
                    if (hasBlockXrun) {
                        self->recordSample(id, name, blockXrun, nowMs);
                    } else if (hasInfoXrun) {
                        self->recordSample(id, name, infoXrun, nowMs);
                    }
                }
            }
        }
    }

    bool pwInited_ = false;
    struct pw_thread_loop *loop_ = nullptr;
    struct pw_context *context_ = nullptr;
    struct pw_core *core_ = nullptr;
    struct pw_registry *registry_ = nullptr;
    struct pw_proxy *profiler_ = nullptr;
    struct spa_source *reconnectTimer_ = nullptr;

    struct pw_core_events coreEvents_{};
    struct pw_registry_events registryEvents_{};
    struct pw_profiler_events profilerEvents_{};
    struct pw_proxy_events profilerProxyEvents_{};

    struct spa_hook coreListener_{};
    struct spa_hook registryListener_{};
    struct spa_hook profilerListener_{};
    struct spa_hook profilerProxyListener_{};

    int syncSeq_ = -1;
    bool shuttingDown_ = false;
    bool needReconnect_ = false;

    std::mutex mu_;
    bool connected_ = false;
    bool initialSyncDone_ = false;
    bool hasEverSynced_ = false;
    std::unordered_map<uint32_t, ActiveNode> nodesById_;
    std::unordered_map<std::string, NodeTotal> totals_;
    std::deque<ErrorEvent> events_;
};

}  // namespace

std::unique_ptr<IPipeWireProvider> PosixPlatform::createPipeWireProvider() {
    return std::make_unique<PipeWireMonitor>();
}

}  // namespace yad

#endif  // YAD_HAVE_PIPEWIRE
