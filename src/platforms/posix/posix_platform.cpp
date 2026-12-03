#include "yad/posix_platform.hpp"

#ifdef YAD_HAVE_TURBOJPEG
#include <turbojpeg.h>
#endif

#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace yad {

PosixPlatform::PosixPlatform(bool enableLocalSys) : enableLocalSys_(enableLocalSys) {}
PosixPlatform::~PosixPlatform() = default;

uint64_t PosixPlatform::nowMs() const {
    using namespace std::chrono;
    static const auto t0 = steady_clock::now();
    return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now() - t0).count());
}

std::time_t PosixPlatform::nowWallSec() const {
    return std::time(nullptr);
}

uint64_t PosixPlatform::nowWallMs() const {
    using namespace std::chrono;
    const auto ms = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    return (ms > 0) ? static_cast<uint64_t>(ms) : 0ULL;
}

void PosixPlatform::fillRandom(uint8_t *buf, size_t len) {
    if (!buf || len == 0) return;
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        size_t off = 0;
        while (off < len) {
            const ssize_t n = ::read(fd, buf + off, len - off);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        ::close(fd);
        if (off == len) return;
    }
    for (size_t i = 0; i < len; ++i) {
        buf[i] = static_cast<uint8_t>(std::rand() & 0xFF);
    }
}

std::string PosixPlatform::resolveEnv(const std::string &name) const {
    const char *v = std::getenv(name.c_str());
    return v ? std::string(v) : std::string();
}

std::string PosixPlatform::readFileText(const std::string &path) const {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return {};
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

bool PosixPlatform::decodeJpeg(uint8_t *data, size_t len, size_t capacity, int outW, int outH, Image565 &out,
                               std::string &err) {
#ifdef YAD_HAVE_TURBOJPEG
    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    if (!tj) {
        err = "tj3Init failed";
        return false;
    }
    bool ok = false;
    if (tj3DecompressHeader(tj, data, len) == 0) {
        const int w = tj3Get(tj, TJPARAM_JPEGWIDTH);
        const int h = tj3Get(tj, TJPARAM_JPEGHEIGHT);
        // Smallest libjpeg DCT scaling factor that still covers the target, then bilinear.
        int nsf = 0;
        const tjscalingfactor *sfs = tj3GetScalingFactors(&nsf);
        tjscalingfactor best = {1, 1};
        int bestW = w, bestH = h;
        for (int i = 0; i < nsf; ++i) {
            const int sw = TJSCALED(w, sfs[i]);
            const int sh = TJSCALED(h, sfs[i]);
            if (sw >= outW && sh >= outH && sw * sh < bestW * bestH) {
                best = sfs[i];
                bestW = sw;
                bestH = sh;
            }
        }
        tj3SetScalingFactor(tj, best);
        std::vector<uint8_t> rgb(static_cast<size_t>(bestW) * bestH * 3);
        if (tj3Decompress8(tj, data, len, rgb.data(), bestW * 3, TJPF_RGB) == 0) {
            resampleRgb888To565(rgb.data(), bestW, bestH, bestW * 3, out, outW, outH);
            ok = true;
        }
    }
    if (!ok) err = tj3GetErrorStr(tj);
    tj3Destroy(tj);
    return ok;
#else
    return IPlatform::decodeJpeg(data, len, capacity, outW, outH, out, err);
#endif
}

}  // namespace yad
