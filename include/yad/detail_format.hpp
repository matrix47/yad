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

// True if `key` names a detail line. Appends the numeric snapshot keys it is formatted from to
// `inputs` (if given), so exporters keep them.
bool detailInputs(std::string_view key, std::vector<std::string> *inputs = nullptr);

// Formats the detail line `key` from the snapshot into buf (NUL-terminated). False if `key` is not
// a detail line or its numbers are missing.
bool formatDetail(const Snapshot &snapshot, std::string_view key, char *buf, size_t bufSize);

}  // namespace yad
