#pragma once

#include "yad/platform.hpp"
#include <cstddef>
#include <memory>
#include <vector>

namespace yad {

// Streams made when the config is set and reused: a connection takes one and puts it back,
// so connecting allocates nothing.
class StreamPool {
public:
    void fill(IPlatform &platform, size_t n) {
        if (free_.size() > n) free_.resize(n);
        free_.reserve(n);
        while (free_.size() < n) {
            std::unique_ptr<ITcpTlsStream> s = platform.createStream();
            if (!s) break;
            free_.push_back(std::move(s));
        }
    }

    std::unique_ptr<ITcpTlsStream> take(IPlatform &platform) {
        if (free_.empty()) return platform.createStream();  // the pool was sized too small
        std::unique_ptr<ITcpTlsStream> s = std::move(free_.back());
        free_.pop_back();
        return s;
    }

    void put(std::unique_ptr<ITcpTlsStream> &stream) {
        if (!stream) return;
        stream->close();
        if (free_.size() < free_.capacity()) free_.push_back(std::move(stream));
        else stream.reset();
    }

private:
    std::vector<std::unique_ptr<ITcpTlsStream>> free_;
};

}  // namespace yad
