// =============================================================================
// svpp/sim/vcd.hpp — IEEE 1800-2023 §21.7 Value Change Dump (VCD) Writer
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Streams hierarchical `$scope` / `$var` headers and Postponed/value-change
// records (`#time`, scalar `0!`, vector `b1010 "`, real `r1.5 #`) to disk with
// compact base-94 ASCII VCD identifiers, supporting:
//   - IEEE 1735-2014 IP-protection redaction/exclusion (`IsSignalWaveformAllowed`)
//   - IEEE 1800 §21.7.1.2 scoped `$dumpvars(level, scope...)` depth filtering
//   - `$dumpoff` / `$dumpon` gating, `$dumplimit(bytes)` hard size cap, `$dumpflush`
//   - Multidimensional unpacked array element capture (`mem[i][j]`)
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim {

/// Single `$dumpvars(depth, target)` inclusion rule.
struct VcdDumpRule {
  uint32_t depth = 0;  ///< `0` = all levels under `target`; `1` = direct signals in `target` only.
  std::string target;  ///< Empty = entire design; otherwise scope or signal path.
};

class VcdWriter {
 public:
  VcdWriter() = default;
  ~VcdWriter();
  VcdWriter(const VcdWriter&) = delete;
  VcdWriter& operator=(const VcdWriter&) = delete;

  [[nodiscard]] Status Open(const std::filesystem::path& path, const ir::SimDesign& design,
                            const std::vector<VcdDumpRule>& rules = {});
  void WriteInitial(uint64_t time, const std::vector<Logic4>& values);
  void WriteInitialArrays(const ir::SimDesign& design, const StateBuffer& state);
  void RecordChange(uint64_t time, SignalId id, const Logic4& value);
  void RecordArrayChange(uint64_t time, ArrayId arr, uint32_t linear_idx, const Logic4& value);
  void SetDumpEnabled(bool enabled, uint64_t time, const StateBuffer* state = nullptr);
  void SetDumpLimitBytes(uint64_t limit_bytes) noexcept { dump_limit_bytes_ = limit_bytes; }
  void Flush();
  void Close();

  [[nodiscard]] bool IsOpen() const noexcept { return file_.is_open(); }
  [[nodiscard]] bool IsDumpEnabled() const noexcept { return dump_enabled_; }
  [[nodiscard]] bool HitDumpLimit() const noexcept { return hit_limit_; }
  [[nodiscard]] uint64_t BytesWritten() const noexcept { return bytes_written_; }
  [[nodiscard]] static bool MatchesRules(std::string_view path,
                                         const std::vector<VcdDumpRule>& rules) noexcept;

 private:
  void EmitScopeTree(const ir::SimDesign& design, ScopeId sid,
                     const std::vector<VcdDumpRule>& rules);
  void EmitValue(SignalId id, const Logic4& value);
  void EmitArrayElemValue(ArrayId arr, uint32_t linear_idx, const Logic4& value);
  bool WriteChecked(std::string_view chunk);
  [[nodiscard]] static std::string EncodeId(uint32_t index);

  std::ofstream file_;
  std::vector<std::string> vcd_ids_;
  std::vector<uint32_t> signal_widths_;
  std::vector<bool> signal_is_real_;
  std::vector<bool> signal_included_;
  std::vector<std::vector<std::string>> array_elem_ids_;
  std::vector<uint32_t> array_elem_widths_;
  uint64_t last_time_ = UINT64_MAX;
  uint64_t bytes_written_ = 0;
  uint64_t dump_limit_bytes_ = 0;  ///< `0` = unlimited.
  bool dump_enabled_ = true;
  bool hit_limit_ = false;
};

}  // namespace svpp::sim
