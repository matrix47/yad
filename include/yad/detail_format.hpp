#pragma once

// Detail lines ("3.2/16G", "12% 54°C", "0.59 4.2G", "3d4h") of btop_bar cards.
//
// Providers only publish numbers; the card formats the detail line from them. Configs keep naming
// the line by its key, as `detail_source`: "<pfx>cpu.detail", "load.detail", "mem.detail",
// "swap.detail", "disk[.<item>].detail", "gpu[.<n>].detail", "gpu[.<n>].mem_detail",
// "gpu[.<n>].power_detail", "sys.uptime", "drives.temp_detail", "health.md" (<pfx> is an exporter's host
// prefix such as "matrix."). Those keys are not in the snapshot.

#include "yad/types.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace yad {

// A detail line resolved once (when a card is built): what it shows and the snapshot keys it reads.
struct DetailLine {
    int kind = 0;  // 0: not a detail line
    std::string keys[3];
};

// Resolves `key`; false (and out.kind == 0) if it is not a detail line.
bool prepareDetail(std::string_view key, DetailLine &out);

// Formats a resolved line from the snapshot into buf (NUL-terminated); false if its numbers are
// missing. Builds no strings.
bool formatDetail(const Snapshot &snapshot, const DetailLine &line, char *buf, size_t bufSize);

// True if `key` names a detail line. Appends the numeric snapshot keys it is formatted from to
// `inputs` (if given), so exporters keep them.
bool detailInputs(std::string_view key, std::vector<std::string> *inputs = nullptr);

// prepareDetail + formatDetail.
bool formatDetail(const Snapshot &snapshot, std::string_view key, char *buf, size_t bufSize);

}  // namespace yad
