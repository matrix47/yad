#include "yad/engine.hpp"
#include "yad/posix_platform.hpp"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

// WeAct Studio Display FS V1 (0.96" 80x160 & 3.5" 320x480) USB CDC protocol (VID 1a86, PID fe0c)
enum WeActCmd : uint8_t {
    CMD_SET_ORIENTATION = 0x02,
    CMD_SET_BRIGHTNESS  = 0x03,
    CMD_FULL            = 0x04,
    CMD_SET_BITMAP      = 0x05,
    CMD_FREE            = 0x07,
    CMD_END             = 0x0A,
    CMD_SYSTEM_VERSION  = 0x42,
    CMD_READ            = 0x80,
    CMD_WHO_AM_I        = 0x81,
};

enum class Orientation : uint8_t {
    Portrait         = 0,
    Landscape        = 1,
    ReversePortrait  = 2,
    ReverseLandscape = 3,
};

static std::atomic<bool> g_stop{false};

static void onSignal(int) {
    g_stop.store(true, std::memory_order_relaxed);
}

static std::string readTrimmed(const std::string &path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return {};
    std::string s;
    std::getline(ifs, s);
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    return s;
}

static std::string toLower(std::string s) {
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

static bool parseSize(const std::string &s, int &w, int &h) {
    const size_t x = s.find_first_of("xX");
    if (x == std::string::npos) return false;
    const int pw = std::atoi(s.substr(0, x).c_str());
    const int ph = std::atoi(s.substr(x + 1).c_str());
    if (pw < 16 || ph < 16) return false;
    w = pw;
    h = ph;
    return true;
}

static bool parseOrientation(const std::string &s, Orientation &out) {
    const std::string v = toLower(s);
    if (v == "portrait" || v == "0") { out = Orientation::Portrait; return true; }
    if (v == "landscape" || v == "1") { out = Orientation::Landscape; return true; }
    if (v == "reverse_portrait" || v == "portrait_flip" || v == "2") { out = Orientation::ReversePortrait; return true; }
    if (v == "reverse_landscape" || v == "landscape_flip" || v == "3") { out = Orientation::ReverseLandscape; return true; }
    return false;
}

static Orientation flipOrientation(Orientation o) {
    switch (o) {
        case Orientation::Portrait:         return Orientation::ReversePortrait;
        case Orientation::ReversePortrait:  return Orientation::Portrait;
        case Orientation::Landscape:        return Orientation::ReverseLandscape;
        case Orientation::ReverseLandscape: return Orientation::Landscape;
    }
    return o;
}

static bool isLandscape(Orientation o) {
    return o == Orientation::Landscape || o == Orientation::ReverseLandscape;
}

// Auto-discover /dev/ttyACM* matching WeAct Studio USB VID:PID 1a86:fe0c (and optional USB serial).
static std::string findWeActTty(const std::string &wantSerial) {
    DIR *dir = ::opendir("/sys/class/tty");
    if (!dir) return {};
    std::vector<std::string> candidates;
    while (struct dirent *ent = ::readdir(dir)) {
        if (std::strncmp(ent->d_name, "ttyACM", 6) == 0) {
            candidates.emplace_back(ent->d_name);
        }
    }
    ::closedir(dir);
    std::sort(candidates.begin(), candidates.end());

    const std::string wantLower = toLower(wantSerial);
    for (const auto &ttyName : candidates) {
        char resolved[PATH_MAX];
        const std::string sysLink = "/sys/class/tty/" + ttyName + "/device";
        if (!::realpath(sysLink.c_str(), resolved)) continue;

        // Walk up sysfs parents to find idVendor / idProduct on the USB device directory.
        std::filesystem::path p(resolved);
        for (int depth = 0; depth < 5 && !p.empty() && p != "/"; ++depth, p = p.parent_path()) {
            const std::string vid = toLower(readTrimmed((p / "idVendor").string()));
            const std::string pid = toLower(readTrimmed((p / "idProduct").string()));
            if (vid.empty() || pid.empty()) continue;
            if (vid == "1a86" && pid == "fe0c") {
                if (!wantLower.empty()) {
                    const std::string ser = toLower(readTrimmed((p / "serial").string()));
                    if (ser != wantLower) break;
                }
                return "/dev/" + ttyName;
            }
            break;
        }
    }
    return {};
}

class WeActDisplay {
public:
    ~WeActDisplay() { close(false); }

    bool isOpen() const { return fd_ >= 0; }
    const std::string &devicePath() const { return devPath_; }
    const std::string &modelInfo() const { return modelInfo_; }
    const std::string &fwVersion() const { return fwVersion_; }
    int nativeWidth() const { return nativeW_; }
    int nativeHeight() const { return nativeH_; }

    bool open(const std::string &path) {
        close(false);
        int fd = ::open(path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return false;

        struct termios tio {};
        if (::tcgetattr(fd, &tio) != 0) {
            ::close(fd);
            return false;
        }
        ::cfmakeraw(&tio);
        ::cfsetispeed(&tio, B115200);
        ::cfsetospeed(&tio, B115200);
        tio.c_cflag |= (CLOCAL | CREAD | CS8);
        tio.c_cflag &= ~(PARENB | CSTOPB | CRTSCTS);
        if (::tcsetattr(fd, TCSANOW, &tio) != 0) {
            ::close(fd);
            return false;
        }

        int modemBits = TIOCM_DTR | TIOCM_RTS;
        (void)::ioctl(fd, TIOCMBIS, &modemBits);
        ::tcflush(fd, TCIOFLUSH);

        fd_ = fd;
        devPath_ = path;
        modelInfo_.clear();
        fwVersion_.clear();
        nativeW_ = 80;
        nativeH_ = 160;

        queryIdentity();
        return true;
    }

    void close(bool blankScreen) {
        if (fd_ < 0) return;
        if (blankScreen) {
            (void)fillSolid(curW_, curH_, 0);
            (void)setBrightness(0, 200);
            const uint8_t freeCmd[2] = {CMD_FREE, CMD_END};
            (void)writeAll(freeCmd, sizeof(freeCmd), 300);
            (void)::tcdrain(fd_);
        }
        ::close(fd_);
        fd_ = -1;
    }

    bool configure(Orientation orient, int width, int height, int brightnessPct) {
        curW_ = width;
        curH_ = height;
        const uint8_t orientCmd[3] = {CMD_SET_ORIENTATION, static_cast<uint8_t>(orient), CMD_END};
        if (!writeAll(orientCmd, sizeof(orientCmd), 1000)) return false;
        if (!fillSolid(width, height, 0)) return false;
        if (!setBrightness(brightnessPct, 500)) return false;
        return true;
    }

    bool setBrightness(int levelPct, uint16_t fadeMs = 500) {
        levelPct = std::clamp(levelPct, 0, 100);
        const uint8_t pwm = static_cast<uint8_t>((levelPct * 255 + 50) / 100);
        const uint8_t cmd[5] = {
            CMD_SET_BRIGHTNESS,
            pwm,
            static_cast<uint8_t>(fadeMs & 0xFF),
            static_cast<uint8_t>((fadeMs >> 8) & 0xFF),
            CMD_END
        };
        return writeAll(cmd, sizeof(cmd), 1000);
    }

    bool fillSolid(int w, int h, uint16_t rgb565) {
        if (w <= 0 || h <= 0) return true;
        const uint16_t xe = static_cast<uint16_t>(w - 1);
        const uint16_t ye = static_cast<uint16_t>(h - 1);
        const uint8_t cmd[12] = {
            CMD_FULL,
            0, 0,
            0, 0,
            static_cast<uint8_t>(xe & 0xFF), static_cast<uint8_t>((xe >> 8) & 0xFF),
            static_cast<uint8_t>(ye & 0xFF), static_cast<uint8_t>((ye >> 8) & 0xFF),
            static_cast<uint8_t>(rgb565 & 0xFF), static_cast<uint8_t>((rgb565 >> 8) & 0xFF),
            CMD_END
        };
        return writeAll(cmd, sizeof(cmd), 1000);
    }

    bool blitRgb565(int x, int y, int w, int h, const uint16_t *pixels) {
        if (w <= 0 || h <= 0 || !pixels) return false;
        const uint16_t x0 = static_cast<uint16_t>(x);
        const uint16_t y0 = static_cast<uint16_t>(y);
        const uint16_t x1 = static_cast<uint16_t>(x + w - 1);
        const uint16_t y1 = static_cast<uint16_t>(y + h - 1);
        const uint8_t hdr[10] = {
            CMD_SET_BITMAP,
            static_cast<uint8_t>(x0 & 0xFF), static_cast<uint8_t>((x0 >> 8) & 0xFF),
            static_cast<uint8_t>(y0 & 0xFF), static_cast<uint8_t>((y0 >> 8) & 0xFF),
            static_cast<uint8_t>(x1 & 0xFF), static_cast<uint8_t>((x1 >> 8) & 0xFF),
            static_cast<uint8_t>(y1 & 0xFF), static_cast<uint8_t>((y1 >> 8) & 0xFF),
            CMD_END
        };
        if (!writeAll(hdr, sizeof(hdr), 1000)) return false;

        const auto *bytes = reinterpret_cast<const uint8_t *>(pixels);
        const size_t totalBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 2u;
        const size_t chunkSize = static_cast<size_t>(std::max(64, w * 4));
        for (size_t off = 0; off < totalBytes; off += chunkSize) {
            const size_t n = std::min(chunkSize, totalBytes - off);
            if (!writeAll(bytes + off, n, 1500)) return false;
        }
        return true;
    }

private:
    bool writeAll(const uint8_t *data, size_t len, int timeoutMs) {
        if (fd_ < 0) return false;
        size_t sent = 0;
        while (sent < len) {
            const ssize_t n = ::write(fd_, data + sent, len - sent);
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfd{fd_, POLLOUT, 0};
                const int pr = ::poll(&pfd, 1, timeoutMs);
                if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
                continue;
            }
            return false;
        }
        return true;
    }

    std::string readReply(uint8_t expectedTag, int timeoutMs) {
        std::string buf;
        struct pollfd pfd{fd_, POLLIN, 0};
        while (buf.size() < 128) {
            const int pr = ::poll(&pfd, 1, timeoutMs);
            if (pr <= 0) break;
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            uint8_t tmp[64];
            const ssize_t n = ::read(fd_, tmp, sizeof(tmp));
            if (n <= 0) break;
            buf.append(reinterpret_cast<const char *>(tmp), static_cast<size_t>(n));
            if (buf.find('\n') != std::string::npos) break;
            timeoutMs = 30;
        }
        ::tcflush(fd_, TCIFLUSH);
        if (buf.size() < 2 || static_cast<uint8_t>(buf[0]) != expectedTag) return {};
        size_t end = buf.find('\n');
        if (end == std::string::npos) end = buf.size();
        std::string payload = buf.substr(1, end - 1);
        while (!payload.empty() && (payload.back() == '\r' || payload.back() == ' ' || payload.back() == '\0')) {
            payload.pop_back();
        }
        return payload;
    }

    void queryIdentity() {
        const uint8_t whoCmd[2] = {CMD_WHO_AM_I, CMD_END};
        if (writeAll(whoCmd, sizeof(whoCmd), 300)) {
            modelInfo_ = readReply(CMD_WHO_AM_I, 150);
            // Parse "(80 x 160)" or "(320 x 480)" from WHO_AM_I response if present.
            const size_t lp = modelInfo_.find_last_of('(');
            const size_t rp = modelInfo_.find_last_of(')');
            if (lp != std::string::npos && rp != std::string::npos && rp > lp + 3) {
                const std::string dim = modelInfo_.substr(lp + 1, rp - lp - 1);
                const size_t xpos = dim.find('x');
                if (xpos != std::string::npos) {
                    const int pw = std::atoi(dim.substr(0, xpos).c_str());
                    const int ph = std::atoi(dim.substr(xpos + 1).c_str());
                    if (pw >= 16 && ph >= 16) {
                        nativeW_ = pw;
                        nativeH_ = ph;
                    }
                }
            }
        }
        const uint8_t verCmd[2] = {static_cast<uint8_t>(CMD_SYSTEM_VERSION | CMD_READ), CMD_END};
        if (writeAll(verCmd, sizeof(verCmd), 300)) {
            fwVersion_ = readReply(static_cast<uint8_t>(CMD_SYSTEM_VERSION | CMD_READ), 150);
        }
    }

    int fd_ = -1;
    std::string devPath_;
    std::string modelInfo_;
    std::string fwVersion_;
    int nativeW_ = 80;
    int nativeH_ = 160;
    int curW_ = 80;
    int curH_ = 160;
};

static void printUsage(const char *argv0) {
    std::fprintf(stderr,
                 "Usage: %s [options]\n"
                 "  -c, --config <file>        Path to dashboard JSON config\n"
                 "  -D, --device <path|auto>   Serial device path or 'auto' (default: auto)\n"
                 "      --serial <id>          Match specific USB serial when --device auto\n"
                 "  -o, --orientation <mode>   portrait | reverse_portrait | landscape | reverse_landscape\n"
                 "  -F, --flip                 Rotate 180 degrees (e.g. upside-down USB slot)\n"
                 "  -b, --brightness <0..100>  Backlight brightness percent (default: 80)\n"
                 "  -s, --size <WxH>           Override logical panel size (default: auto from device)\n"
                 "  -n, --node-exporter <url>  Add/override node_exporter URL (repeatable)\n"
                 "      --no-local             Disable local /proc+NVML provider\n"
                 "  -p, --page <index>         Initial page index (0-based, default 0)\n"
                 "      --once                 Render and send a single warmed-up frame, then exit\n",
                 argv0);
}

static bool loadEngineConfig(yad::YadEngine &engine,
                             const std::string &path,
                             const std::vector<std::string> &cliExporters,
                             std::string &err) {
    yad::DashboardConfig cfg;
    if (!yad::DashboardConfig::loadFromFile(path, cfg, &err)) {
        return false;
    }
    if (!cliExporters.empty()) {
        yad::NodeExporterTarget t;
        t.name = "default";
        t.urls = cliExporters;
        t.pollMs = 1000;
        cfg.nodeExporters.clear();
        cfg.nodeExporters.push_back(std::move(t));
    }
    engine.setConfig(cfg);
    return true;
}

}  // namespace

int main(int argc, char *argv[]) {
    std::string configPath;
    std::string deviceArg = "auto";
    std::string wantSerial;
    Orientation orient = Orientation::Portrait;
    bool flip = false;
    int brightness = 80;
    int overrideW = 0, overrideH = 0;
    std::vector<std::string> cliExporters;
    bool noLocal = false;
    int initialPage = 0;
    bool once = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto needVal = [&](const char *flag) -> const char * {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing argument for %s\n", flag);
                std::exit(1);
            }
            return argv[++i];
        };
        if (arg == "-h" || arg == "--help") {
            printUsage(argv[0]);
            return 0;
        } else if (arg == "-c" || arg == "--config") {
            configPath = needVal("-c");
        } else if (arg == "-D" || arg == "--device") {
            deviceArg = needVal("-D");
        } else if (arg == "--serial") {
            wantSerial = needVal("--serial");
        } else if (arg == "-o" || arg == "--orientation") {
            if (!parseOrientation(needVal("-o"), orient)) {
                std::fprintf(stderr, "Invalid --orientation\n");
                return 1;
            }
        } else if (arg == "-F" || arg == "--flip") {
            flip = !flip;
        } else if (arg == "-b" || arg == "--brightness") {
            brightness = std::clamp(std::atoi(needVal("-b")), 0, 100);
        } else if (arg == "-s" || arg == "--size") {
            if (!parseSize(needVal("-s"), overrideW, overrideH)) {
                std::fprintf(stderr, "Invalid --size\n");
                return 1;
            }
        } else if (arg == "-n" || arg == "--node-exporter") {
            cliExporters.emplace_back(needVal("-n"));
        } else if (arg == "--no-local") {
            noLocal = true;
        } else if (arg == "-p" || arg == "--page") {
            initialPage = std::max(0, std::atoi(needVal("-p")));
        } else if (arg == "--once") {
            once = true;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", arg.c_str());
            return 1;
        }
    }

    if (flip) orient = flipOrientation(orient);

    if (configPath.empty()) {
        std::vector<std::string> candidates;
        if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
            candidates.push_back(std::string(xdg) + "/yad/weact.json");
        }
        if (const char *home = std::getenv("HOME"); home && *home) {
            candidates.push_back(std::string(home) + "/.config/yad/weact.json");
            candidates.push_back(std::string(home) + "/.config/G19Daemon/weact_096.json");
        }
        candidates.emplace_back("/etc/yad/weact.json");
        candidates.emplace_back(YAD_WEACT_DEFAULT_CONFIG_PATH);
#ifdef YAD_WEACT_SOURCE_CONFIG_PATH
        candidates.emplace_back(YAD_WEACT_SOURCE_CONFIG_PATH);
#endif
        for (const auto &cand : candidates) {
            if (!cand.empty() && std::filesystem::exists(cand)) {
                configPath = cand;
                break;
            }
        }
        if (configPath.empty()) configPath = YAD_WEACT_DEFAULT_CONFIG_PATH;
    }

    struct sigaction sa {};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    ::signal(SIGPIPE, SIG_IGN);

    int width = (overrideW > 0) ? overrideW : (isLandscape(orient) ? 160 : 80);
    int height = (overrideH > 0) ? overrideH : (isLandscape(orient) ? 80 : 160);

    yad::PosixPlatform platform(!noLocal);
    yad::YadEngine engine(platform, width, height, yad::PixelFormat::RGB565, 0);

    std::string err;
    if (!loadEngineConfig(engine, configPath, cliExporters, err)) {
        std::fprintf(stderr, "Config error: %s\n", err.c_str());
        return 1;
    }
    if (initialPage > 0) engine.setPage(initialPage);

    // Watch config file directory via inotify for live reload
    const std::filesystem::path cfgFsPath = std::filesystem::weakly_canonical(configPath);
    const std::string watchDir = cfgFsPath.parent_path().string();
    const std::string watchName = cfgFsPath.filename().string();
    int inotifyFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int watchWd = (inotifyFd >= 0 && !watchDir.empty())
                      ? ::inotify_add_watch(inotifyFd, watchDir.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO)
                      : -1;

    WeActDisplay display;
    bool loggedWaiting = false;
    uint64_t lastOpenAttemptMs = 0;

    auto ensureConnected = [&](uint64_t nowMs) -> bool {
        if (display.isOpen()) return true;
        if (lastOpenAttemptMs != 0 && (nowMs - lastOpenAttemptMs) < 1000ULL) return false;
        lastOpenAttemptMs = nowMs;

        const std::string path = (toLower(deviceArg) == "auto") ? findWeActTty(wantSerial) : deviceArg;
        if (path.empty() || !display.open(path)) {
            if (!loggedWaiting) {
                std::fprintf(stderr, "yad_weact: waiting for WeAct USB display (%s)...\n",
                             toLower(deviceArg) == "auto" ? "1a86:fe0c" : deviceArg.c_str());
                loggedWaiting = true;
            }
            return false;
        }

        if (overrideW == 0 && overrideH == 0) {
            const int nw = display.nativeWidth();
            const int nh = display.nativeHeight();
            width = isLandscape(orient) ? std::max(nw, nh) : std::min(nw, nh);
            height = isLandscape(orient) ? std::min(nw, nh) : std::max(nw, nh);
            engine.resize(width, height);
        }

        if (!display.configure(orient, width, height, brightness)) {
            display.close(false);
            return false;
        }

        loggedWaiting = false;
        std::fprintf(stderr, "yad_weact: connected %s [%dx%d, brightness=%d%%] %s %s\n",
                     path.c_str(), width, height, brightness,
                     display.modelInfo().empty() ? "" : display.modelInfo().c_str(),
                     display.fwVersion().empty() ? "" : ("(" + display.fwVersion() + ")").c_str());
        return true;
    };

    auto renderAndPush = [&](bool sampleSensors, std::time_t wallSec) -> bool {
        engine.beginFrame(sampleSensors, wallSec);
        const yad::Framebuffer &fb = engine.renderStrip(0, engine.height());
        if (!display.isOpen()) return false;
        if (!display.blitRgb565(0, 0, fb.width(), fb.stripHeight(), fb.data565())) {
            std::fprintf(stderr, "yad_weact: display disconnected (%s)\n", display.devicePath().c_str());
            display.close(false);
            return false;
        }
        return true;
    };

    if (once) {
        if (!ensureConnected(platform.nowMs())) {
            std::fprintf(stderr, "yad_weact: failed to open WeAct display\n");
            if (inotifyFd >= 0) ::close(inotifyFd);
            return 1;
        }
        // Brief warmup so CPU% and network/disk byte deltas settle before the single frame.
        const uint64_t t0 = platform.nowMs();
        while (!g_stop.load(std::memory_order_relaxed) && (platform.nowMs() - t0) < 350ULL) {
            engine.step();
            ::usleep(10000);
        }
        const uint64_t nowWall = platform.nowWallMs();
        const bool ok = renderAndPush(true, static_cast<std::time_t>(nowWall / 1000ULL));
        display.close(false);  // leave the rendered frame visible in --once mode
        if (inotifyFd >= 0) ::close(inotifyFd);
        return ok ? 0 : 1;
    }

    uint64_t nextRenderWallMs = 0;
    if (ensureConnected(platform.nowMs())) {
        const uint64_t initWall = platform.nowWallMs();
        renderAndPush(true, static_cast<std::time_t>(initWall / 1000ULL));
        engine.step();
        nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(
            initWall, static_cast<uint64_t>(engine.getIntervalMs()));
    }

    while (!g_stop.load(std::memory_order_relaxed)) {
        if (inotifyFd >= 0 && watchWd >= 0) {
            char ibuf[1024];
            const ssize_t len = ::read(inotifyFd, ibuf, sizeof(ibuf));
            bool reload = false;
            for (ssize_t off = 0; len > 0 && off < len;) {
                auto *iev = reinterpret_cast<struct inotify_event *>(ibuf + off);
                if (iev->len > 0 && watchName == iev->name) reload = true;
                off += static_cast<ssize_t>(sizeof(struct inotify_event)) + iev->len;
            }
            if (reload && loadEngineConfig(engine, configPath, cliExporters, err)) {
                std::fprintf(stderr, "yad_weact: reloaded %s\n", configPath.c_str());
                const uint64_t nowWall = platform.nowWallMs();
                renderAndPush(true, static_cast<std::time_t>(nowWall / 1000ULL));
                engine.step();
                nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(
                    nowWall, static_cast<uint64_t>(engine.getIntervalMs()));
            }
        }

        const uint64_t nowMs = platform.nowMs();
        const bool wasOpen = display.isOpen();
        if (ensureConnected(nowMs) && !wasOpen) {
            const uint64_t nowWall = platform.nowWallMs();
            renderAndPush(true, static_cast<std::time_t>(nowWall / 1000ULL));
            nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(
                nowWall, static_cast<uint64_t>(engine.getIntervalMs()));
        }

        engine.step();
        const uint64_t nowWall = platform.nowWallMs();
        const uint64_t interval = static_cast<uint64_t>(engine.getIntervalMs());
        if (nextRenderWallMs == 0 || nextRenderWallMs > nowWall + interval + 1000ULL) {
            nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(nowWall, interval);
        }
        if (nowWall >= nextRenderWallMs) {
            renderAndPush(true, static_cast<std::time_t>(nowWall / 1000ULL));
            nextRenderWallMs = yad::YadEngine::advanceAlignedWallMs(nextRenderWallMs, nowWall, interval);
        }

        ::usleep(15000);
    }

    display.close(true);
    if (inotifyFd >= 0) ::close(inotifyFd);
    return 0;
}
