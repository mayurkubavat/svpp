#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "svl/wavedb/wavedb.hpp"

namespace svl::wavedb::detail {

std::string FormatSvValue(const Logic4& v);
void AnalyzeXz(const Logic4& v, bool& has_x, bool& has_z, uint32_t& count,
               std::vector<uint32_t>& bits, size_t max_bits = 32);
std::string FormatLoc(const ir::SimDesign& design, SourceLoc loc);

}  // namespace svl::wavedb::detail
