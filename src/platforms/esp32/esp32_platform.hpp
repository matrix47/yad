#pragma once

#include "yad/platform.hpp"
#include <unordered_map>

namespace yad {

class Esp32Platform : public IPlatform {
public:
    Esp32Platform() = default;
    ~Esp32Platform() override = default;

    // Makes, in the calling task, what would otherwise be made on first use in it: the DNS
    // resolver, newlib's time locks and big-number cache (strtod, printf("%f")), lwIP's
    // per-thread semaphore. Called before the loop that should allocate nothing.
    void prepareLoopTask();

    // What resolveEnv() returns for `name` (there is no process environment on the device).
    void setEnv(const std::string &name, const std::string &value) { env_[name] = value; }
    void setToken(const std::string &token) { setEnv("HA_TOKEN", token); }
    void setFileOverride(const std::string &path, const std::string &content) { files_[path] = content; }

    std::unique_ptr<ITcpTlsStream> createStream() override;
    std::unique_ptr<ILocalSysProvider> createLocalSysProvider() override { return nullptr; }

    uint64_t nowMs() const override;
    std::time_t nowWallSec() const override;
    void fillRandom(uint8_t *buf, size_t len) override;
    std::string resolveEnv(const std::string &name) const override;
    std::string readFileText(const std::string &path) const override;

    PixelAllocator pixelAllocator() const override;
    bool preferScrapeGzip() const override;
    size_t gzipBufferReserve() const override;

private:
    std::unordered_map<std::string, std::string> env_;
    std::unordered_map<std::string, std::string> files_;
};

}  // namespace yad
