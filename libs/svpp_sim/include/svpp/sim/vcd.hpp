// =============================================================================
// svpp/sim/vcd.hpp — IEEE 1364-2005 §18.2 Value Change Dump (VCD) Writer
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Streams hierarchical `$scope` / `$var` headers and Postponed-region value
// changes (`#time`, scalar `0!`, vector `b1010 "`) to disk with compact
// base-94 ASCII VCD identifiers (`!`, `"`, ..., `~`, `!!`, ...).
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim {

class VcdWriter {
 public:
  VcdWriter() = default;
  ~VcdWriter();
  VcdWriter(const VcdWriter&) = delete;
  VcdWriter& operator=(const VcdWriter&) = delete;

  [[nodiscard]] Status Open(const std::filesystem::path& path, const ir::SimDesign& design);
  void WriteInitial(uint64_t time, const std::vector<Logic4>& values);
  void RecordChange(uint64_t time, SignalId id, const Logic4& value);
  void Flush();
  void Close();

  [[nodiscard]] bool IsOpen() const noexcept { return file_.is_open(); }

 private:
  void EmitScopeTree(const ir::SimDesign& design, ScopeId sid);
  void EmitValue(SignalId id, const Logic4& value);
  [[nodiscard]] static std::string EncodeId(uint32_t index);

  std::ofstream file_;
  std::vector<std::string> vcd_ids_;
  std::vector<uint32_t> signal_widths_;
  std::vector<bool> signal_is_real_;
  uint64_t last_time_ = UINT64_MAX;
};

}  // namespace svpp::sim
