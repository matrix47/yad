#pragma once

#include "yad/net_proto.hpp"

namespace yad::detail {

// "<method> <path> HTTP/1.1\r\nHost: <host>[:<port>]", the port only when not the default.
void appendRequestStart(std::string &out, std::string_view method, const ParsedUrl &url);

#ifndef YAD_HAS_ZLIB
bool inflateGzipBuffer(const uint8_t *src, size_t len, FunctionRef<void(const char *, size_t)> onChunk);
#endif

}  // namespace yad::detail
