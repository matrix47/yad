#include "alloc_stats.hpp"
#include "yad/engine.hpp"
#include "yad/function_ref.hpp"
#include "yad/posix_platform.hpp"

#include <SDL3/SDL.h>
#include <png.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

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

static bool saveEnginePng(const std::string &path, yad::YadEngine &engine, bool sampleSensors = true) {
    FILE *fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) {
        std::fclose(fp);
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (!info || setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        std::fclose(fp);
        return false;
    }

    const int w = engine.width();
    const int h = engine.height();
    png_init_io(png, fp);
    png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h),
                 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    engine.beginFrame(sampleSensors);
    const int stepH = std::max(1, engine.stripHeight());
    std::vector<uint8_t> rowRgb(static_cast<size_t>(w) * 3);

    for (int y0 = 0; y0 < h; y0 += stepH) {
        const yad::Framebuffer &fb = engine.renderStrip(y0, stepH);
        const int rows = fb.stripHeight();
        for (int sy = 0; sy < rows; ++sy) {
            if (fb.format() == yad::PixelFormat::RGB32) {
                const uint32_t *src = fb.data32() + static_cast<size_t>(sy) * w;
                for (int x = 0; x < w; ++x) {
                    const uint32_t px = src[x];
                    rowRgb[x * 3 + 0] = static_cast<uint8_t>((px >> 16) & 0xFF);
                    rowRgb[x * 3 + 1] = static_cast<uint8_t>((px >> 8) & 0xFF);
                    rowRgb[x * 3 + 2] = static_cast<uint8_t>(px & 0xFF);
                }
            } else {
                const uint16_t *src = fb.data565() + static_cast<size_t>(sy) * w;
                for (int x = 0; x < w; ++x) {
                    const uint16_t px = src[x];
                    const uint8_t r5 = static_cast<uint8_t>((px >> 11) & 0x1F);
                    const uint8_t g6 = static_cast<uint8_t>((px >> 5) & 0x3F);
                    const uint8_t b5 = static_cast<uint8_t>(px & 0x1F);
                    rowRgb[x * 3 + 0] = static_cast<uint8_t>((r5 << 3) | (r5 >> 2));
                    rowRgb[x * 3 + 1] = static_cast<uint8_t>((g6 << 2) | (g6 >> 4));
                    rowRgb[x * 3 + 2] = static_cast<uint8_t>((b5 << 3) | (b5 >> 2));
                }
            }
            png_write_row(png, rowRgb.data());
        }
    }

    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    std::fclose(fp);
    return true;
}

static void printUsage(const char *argv0) {
    std::fprintf(stderr,
                 "Usage: %s [options]\n"
                 "  -c, --config <file>        Path to dashboard JSON config\n"
                 "  -d, --dump <png_file>      Render frame to PNG and exit (headless)\n"
                 "  -s, --size <WxH>           Panel size (default 320x240)\n"
                 "  -f, --format <rgb32|rgb565> Pixel format (default rgb32)\n"
                 "      --strip-lines <N>      Low-RAM strip height in rows (1=scanline, 0=full)\n"
                 "  -n, --node-exporter <url>  Add/override node_exporter URL (repeatable)\n"
                 "      --no-local             Disable local /proc+NVML provider\n"
                 "  -p, --page <index>         Initial page index (0-based, default 0)\n"
                 "      --wait-ms <ms>         Wait duration before --dump (default 350)\n"
                 "      --zoom <1..4>          Initial SDL window zoom (default 2)\n"
                 "      --alloc-stats <s>      Headless: run the device loop, switching pages, and count\n"
                 "                             heap allocations per phase for <s> seconds after a\n"
                 "                             warm-up that visits every page once\n"
                 "      --switch-ms <ms>       Page switch interval for --alloc-stats (default 5000)\n"
                 "      --alloc-sites <N>      With --alloc-stats: the N call sites allocating most, per\n"
                 "                             phase (needs debug info: RelWithDebInfo or Debug)\n",
                 argv0);
}

// Taps a grid over the screen, drawing a frame after each tap that did something, and goes back to
// the page it started on. Returns the taps made.
static int tapSweep(yad::YadEngine &engine, yad::FunctionRef<void()> drawStrips) {
    constexpr int kCols = 8, kRows = 6;
    const int page = engine.currentPage();
    for (int r = 0; r < kRows; ++r) {
        for (int c = 0; c < kCols; ++c) {
            const int x = (2 * c + 1) * engine.width() / (2 * kCols);
            const int y = (2 * r + 1) * engine.height() / (2 * kRows);
            if (engine.handleTap(x, y)) {
                (void)engine.takeAppRequest();  // the preview runs no apps
                engine.beginFrame(false);
                drawStrips();
            }
        }
    }
    engine.setPage(page);
    return kCols * kRows;
}

// The device loop (a frame every refresh interval, drawn strip by strip; engine steps in between),
// switching to the next page every switchMs, for durationMs, and tapping all over the screen halfway
// between switches. Counts frames, page switches and taps.
static void runDeviceLoop(yad::YadEngine &engine, yad::IPlatform &platform, uint64_t durationMs,
                          uint64_t switchMs, int &frames, int &switches, int &taps) {
    using allocstats::Phase;
    using allocstats::Scope;
    const int stepH = std::max(1, engine.stripHeight());
    auto drawStrips = [&]() {
        for (int y0 = 0; y0 < engine.height(); y0 += stepH) engine.renderStrip(y0, stepH);
    };
    frames = switches = taps = 0;
    const uint64_t t0 = platform.nowMs();
    uint64_t nextFrame = t0, nextSwitch = t0 + switchMs, nextTaps = t0 + switchMs / 2;
    while (platform.nowMs() - t0 < durationMs) {
        const uint64_t now = platform.nowMs();
        if (now >= nextTaps) {
            {
                Scope s(Phase::Tap);
                taps += tapSweep(engine, drawStrips);
            }
            nextTaps += switchMs;
        } else if (now >= nextSwitch) {
            {
                Scope s(Phase::PageSwitch);
                engine.nextPage();
                engine.beginFrame(false);
                drawStrips();
            }
            ++switches;
            nextSwitch += switchMs;
            nextFrame = now + static_cast<uint64_t>(engine.getIntervalMs());
        } else if (now >= nextFrame) {
            {
                Scope s(Phase::Frame);
                engine.beginFrame(true);
            }
            {
                Scope s(Phase::Render);
                drawStrips();
            }
            ++frames;
            nextFrame += static_cast<uint64_t>(engine.getIntervalMs());
        }
        {
            Scope s(Phase::Step);
            engine.step();
        }
        usleep(10000);
    }
}

static int runAllocStats(yad::YadEngine &engine, yad::IPlatform &platform, int seconds, int switchMs,
                         int sites) {
    using allocstats::Phase;
    allocstats::start(sites > 0);
    const int pages = std::max(1, engine.pageCount());
    int frames = 0, switches = 0, taps = 0;
    std::printf("warm-up: %d page(s), %d ms each...\n", pages, switchMs);
    std::fflush(stdout);
    runDeviceLoop(engine, platform, static_cast<uint64_t>(pages) * switchMs, switchMs, frames, switches, taps);

    allocstats::resetWindow();
    runDeviceLoop(engine, platform, static_cast<uint64_t>(seconds) * 1000, switchMs, frames, switches, taps);
    allocstats::stop();

    std::printf("\n%d s: %d frames, %d page switches, %d taps, Home Assistant %s\n\n", seconds, frames, switches, taps,
                engine.haConnected() ? "connected" : (engine.haError()[0] == '\0' ? "not connected" : engine.haError()));
    std::printf("  %-26s %9s %11s %12s %10s\n", "phase", "allocs", "bytes", "allocs/each", "bytes/each");
    uint64_t total = 0, totalBytes = 0;
    for (Phase p : {Phase::Step, Phase::Frame, Phase::Render, Phase::PageSwitch, Phase::Tap, Phase::LocalSensors,
                    Phase::PipeWire, Phase::Idle}) {
        const auto t = allocstats::totals(p);
        total += t.allocs;
        totalBytes += t.bytes;
        const int each = (p == Phase::PageSwitch) ? switches : (p == Phase::Tap) ? taps : frames;
        const char *unit = (p == Phase::PageSwitch) ? "switch" : (p == Phase::Tap) ? "tap" : "frame";
        std::printf("  %-26s %9llu %11llu %8llu/%-6s %7llu\n", allocstats::phaseName(p),
                    static_cast<unsigned long long>(t.allocs), static_cast<unsigned long long>(t.bytes),
                    static_cast<unsigned long long>(each ? t.allocs / each : 0), unit,
                    static_cast<unsigned long long>(each ? t.bytes / each : 0));
    }
    std::printf("  %-26s %9llu %11llu   (%llu allocs/s)\n", "total",
                static_cast<unsigned long long>(total), static_cast<unsigned long long>(totalBytes),
                static_cast<unsigned long long>(seconds > 0 ? total / seconds : 0));
    if (sites > 0) allocstats::printSites(sites);
    return 0;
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
    std::string dumpPath;
    int width = 320, height = 240;
    int stripLines = 0;
    yad::PixelFormat format = yad::PixelFormat::RGB32;
    std::vector<std::string> cliExporters;
    bool noLocal = false;
    int initialPage = 0;
    int waitMs = 350;
    int zoom = 2;
    int allocSeconds = 0;
    int switchMs = 5000;
    int allocSites = 0;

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
        } else if (arg == "-d" || arg == "--dump") {
            dumpPath = needVal("-d");
        } else if (arg == "-s" || arg == "--size") {
            if (!parseSize(needVal("-s"), width, height)) {
                std::fprintf(stderr, "Invalid --size\n");
                return 1;
            }
        } else if (arg == "-f" || arg == "--format") {
            const std::string f = needVal("-f");
            if (f == "rgb32") format = yad::PixelFormat::RGB32;
            else if (f == "rgb565") format = yad::PixelFormat::RGB565;
            else {
                std::fprintf(stderr, "Invalid --format (use rgb32 or rgb565)\n");
                return 1;
            }
        } else if (arg == "--strip-lines") {
            stripLines = std::max(0, std::atoi(needVal("--strip-lines")));
        } else if (arg == "-n" || arg == "--node-exporter") {
            cliExporters.emplace_back(needVal("-n"));
        } else if (arg == "--no-local") {
            noLocal = true;
        } else if (arg == "-p" || arg == "--page") {
            initialPage = std::max(0, std::atoi(needVal("-p")));
        } else if (arg == "--wait-ms") {
            waitMs = std::max(50, std::atoi(needVal("--wait-ms")));
        } else if (arg == "--alloc-stats") {
            allocSeconds = std::max(1, std::atoi(needVal("--alloc-stats")));
        } else if (arg == "--switch-ms") {
            switchMs = std::max(500, std::atoi(needVal("--switch-ms")));
        } else if (arg == "--alloc-sites") {
            allocSites = std::max(0, std::atoi(needVal("--alloc-sites")));
        } else if (arg == "--zoom") {
            zoom = std::clamp(std::atoi(needVal("--zoom")), 1, 4);
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", arg.c_str());
            return 1;
        }
    }

    if (configPath.empty()) {
        const char *home = std::getenv("HOME");
        if (home) {
            const std::string userCfg = std::string(home) + "/.config/G19Daemon/dashboard.json";
            if (std::filesystem::exists(userCfg)) configPath = userCfg;
        }
        if (configPath.empty()) configPath = YAD_DEFAULT_CONFIG_PATH;
    }

    allocstats::Platform platform(!noLocal);
    yad::YadEngine engine(platform, width, height, format, stripLines);

    std::string err;
    if (!loadEngineConfig(engine, configPath, cliExporters, err)) {
        std::fprintf(stderr, "Config error: %s\n", err.c_str());
        return 1;
    }
    if (initialPage > 0) {
        engine.setPage(initialPage);
    }

    if (allocSeconds > 0) return runAllocStats(engine, platform, allocSeconds, switchMs, allocSites);

    // Headless PNG dump mode
    if (!dumpPath.empty()) {
        const uint64_t tStart = platform.nowMs();
        // Run the device's frame cycle (prepare + render every refresh interval) while waiting, so
        // history graphs fill up the way they do on hardware.
        uint64_t nextFrameMs = tStart;
        while ((platform.nowMs() - tStart) < static_cast<uint64_t>(waitMs)) {
            if (platform.nowMs() >= nextFrameMs) {
                nextFrameMs += static_cast<uint64_t>(engine.getIntervalMs());
                engine.beginFrame(true);
                const int stepH = std::max(1, engine.stripHeight());
                for (int y0 = 0; y0 < engine.height(); y0 += stepH) engine.renderStrip(y0, stepH);
            }
            engine.step();
            usleep(10000);
        }
        // Extra step window if exporters are active so counter deltas settle
        if (engine.exporterCount() > 0) {
            const uint64_t t2 = platform.nowMs();
            while ((platform.nowMs() - t2) < 600) {
                engine.step();
                usleep(10000);
            }
        }
        if (!saveEnginePng(dumpPath, engine, true)) {
            std::fprintf(stderr, "Failed to save PNG: %s\n", dumpPath.c_str());
            return 1;
        }
        return 0;
    }

    // Interactive SDL3 preview window
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_Window *window = nullptr;
    SDL_Renderer *renderer = nullptr;
    if (!SDL_CreateWindowAndRenderer("YAD Preview (zero-Qt)", width * zoom, height * zoom,
                                     SDL_WINDOW_RESIZABLE, &window, &renderer)) {
        std::fprintf(stderr, "SDL_CreateWindowAndRenderer failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    auto createTex = [&](yad::PixelFormat fmt) -> SDL_Texture * {
        const SDL_PixelFormat sdlFmt = (fmt == yad::PixelFormat::RGB32)
                                           ? SDL_PIXELFORMAT_ARGB8888
                                           : SDL_PIXELFORMAT_RGB565;
        SDL_Texture *tex = SDL_CreateTexture(renderer, sdlFmt, SDL_TEXTUREACCESS_STREAMING, width, height);
        if (tex) SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_NEAREST);
        return tex;
    };

    SDL_Texture *texture = createTex(format);

    // Watch config file directory via inotify for live reload
    const std::filesystem::path cfgFsPath = std::filesystem::weakly_canonical(configPath);
    const std::string watchDir = cfgFsPath.parent_path().string();
    const std::string watchName = cfgFsPath.filename().string();
    int inotifyFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int watchWd = (inotifyFd >= 0 && !watchDir.empty())
                      ? ::inotify_add_watch(inotifyFd, watchDir.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO)
                      : -1;

    auto renderToTexture = [&](bool sampleSensors, std::time_t wallSec) {
        engine.beginFrame(sampleSensors, wallSec);
        if (!texture) return;
        const int stepH = std::max(1, engine.stripHeight());
        for (int y0 = 0; y0 < engine.height(); y0 += stepH) {
            const auto &fb = engine.renderStrip(y0, stepH);
            const SDL_Rect dst{0, fb.stripY(), fb.width(), fb.stripHeight()};
            SDL_UpdateTexture(texture, &dst, fb.rawData(), fb.strideBytes());
        }
    };

    auto updateTitle = [&]() {
        char title[256];
        char stripTag[32] = "";
        if (stripLines > 0) std::snprintf(stripTag, sizeof(stripTag), " strip=%d", engine.stripHeight());
        const char *fmtName = (format == yad::PixelFormat::RGB32) ? "RGB32" : "RGB565";
        std::snprintf(title, sizeof(title),
                      "YAD [%s %dx%d %dx%s] | p.%d/%d | HA: %s | [Arrows:Page R:Reload F:Fmt 1-4:Zoom]",
                      fmtName, width, height, zoom, stripTag,
                      engine.currentPage() + 1, std::max(1, engine.pageCount()),
                      engine.haError()[0] == '\0' ? (engine.haConnected() ? "ok" : "off") : engine.haError());
        SDL_SetWindowTitle(window, title);
    };

    const uint64_t initWall = platform.nowWallMs();
    renderToTexture(true, static_cast<std::time_t>(initWall / 1000ULL));
    engine.step();
    updateTitle();
    uint64_t lastTitleMs = platform.nowMs();
    uint64_t nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(
        initWall, static_cast<uint64_t>(engine.getIntervalMs()));

    bool running = true;
    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_EVENT_QUIT) {
                running = false;
            } else if (ev.type == SDL_EVENT_KEY_DOWN) {
                const SDL_Keycode key = ev.key.key;
                if (key == SDLK_ESCAPE || key == SDLK_Q) {
                    running = false;
                } else if (key == SDLK_RIGHT) {
                    engine.nextPage();
                    const uint64_t nowWall = platform.nowWallMs();
                    renderToTexture(false, static_cast<std::time_t>(nowWall / 1000ULL));
                    engine.step();
                    nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(
                        nowWall, static_cast<uint64_t>(engine.getIntervalMs()));
                    updateTitle();
                } else if (key == SDLK_LEFT) {
                    engine.prevPage();
                    const uint64_t nowWall = platform.nowWallMs();
                    renderToTexture(false, static_cast<std::time_t>(nowWall / 1000ULL));
                    engine.step();
                    nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(
                        nowWall, static_cast<uint64_t>(engine.getIntervalMs()));
                    updateTitle();
                } else if (key == SDLK_R) {
                    if (loadEngineConfig(engine, configPath, cliExporters, err)) {
                        const uint64_t nowWall = platform.nowWallMs();
                        renderToTexture(true, static_cast<std::time_t>(nowWall / 1000ULL));
                        engine.step();
                        nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(
                            nowWall, static_cast<uint64_t>(engine.getIntervalMs()));
                        updateTitle();
                    }
                } else if (key == SDLK_F) {
                    format = (format == yad::PixelFormat::RGB32) ? yad::PixelFormat::RGB565 : yad::PixelFormat::RGB32;
                    engine.setPixelFormat(format);
                    SDL_DestroyTexture(texture);
                    texture = createTex(format);
                    renderToTexture(false, static_cast<std::time_t>(platform.nowWallMs() / 1000ULL));
                    updateTitle();
                } else if (key >= SDLK_1 && key <= SDLK_4) {
                    zoom = static_cast<int>(key - SDLK_0);
                    SDL_SetWindowSize(window, width * zoom, height * zoom);
                    updateTitle();
                }
            } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev.button.button == SDL_BUTTON_LEFT) {
                int winW = width, winH = height;
                SDL_GetWindowSize(window, &winW, &winH);
                const int rx = (winW > 0) ? static_cast<int>((ev.button.x * width) / winW) : static_cast<int>(ev.button.x);
                const int ry = (winH > 0) ? static_cast<int>((ev.button.y * height) / winH) : static_cast<int>(ev.button.y);
                if (engine.handleTap(rx, ry)) {
                    const uint64_t nowWall = platform.nowWallMs();
                    renderToTexture(false, static_cast<std::time_t>(nowWall / 1000ULL));
                    engine.step();
                    nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(
                        nowWall, static_cast<uint64_t>(engine.getIntervalMs()));
                    updateTitle();
                }
            }
        }

        if (inotifyFd >= 0 && watchWd >= 0) {
            char ibuf[1024];
            ssize_t len = ::read(inotifyFd, ibuf, sizeof(ibuf));
            bool reload = false;
            for (ssize_t off = 0; len > 0 && off < len;) {
                auto *iev = reinterpret_cast<struct inotify_event *>(ibuf + off);
                if (iev->len > 0 && watchName == iev->name) reload = true;
                off += static_cast<ssize_t>(sizeof(struct inotify_event)) + iev->len;
            }
            if (reload && loadEngineConfig(engine, configPath, cliExporters, err)) {
                const uint64_t nowWall = platform.nowWallMs();
                renderToTexture(true, static_cast<std::time_t>(nowWall / 1000ULL));
                engine.step();
                nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(
                    nowWall, static_cast<uint64_t>(engine.getIntervalMs()));
                updateTitle();
            }
        }

        engine.step();
        const uint64_t now = platform.nowMs();
        const uint64_t nowWall = platform.nowWallMs();
        const uint64_t interval = static_cast<uint64_t>(engine.getIntervalMs());
        if (nextRenderWallMs > nowWall + interval + 1000ULL) {
            nextRenderWallMs = yad::YadEngine::nextAlignedWallMs(nowWall, interval);
        }
        if (nowWall >= nextRenderWallMs) {
            renderToTexture(true, static_cast<std::time_t>(nowWall / 1000ULL));
            nextRenderWallMs = yad::YadEngine::advanceAlignedWallMs(nextRenderWallMs, nowWall, interval);
        }
        if (now - lastTitleMs >= 500) {
            updateTitle();
            lastTitleMs = now;
        }

        if (texture) {
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
            SDL_RenderClear(renderer);
            SDL_RenderTexture(renderer, texture, nullptr, nullptr);
            SDL_RenderPresent(renderer);
        }

        SDL_Delay(16);
    }

    if (inotifyFd >= 0) ::close(inotifyFd);
    if (texture) SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
